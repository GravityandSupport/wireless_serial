#include "receiver_ota.h"
#include <inttypes.h>
#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "receiver_usb.h"
#include "system_state.h"

static const char *TAG = "receiver_ota";
#define OTA_TIMEOUT_MS 30000 /* 包括等待 PC 数据、结束命令及 HID 端点恢复的最长空闲时间。 */
_Static_assert(RECEIVER_OTA_BUFFER_SIZE > 0 && RECEIVER_OTA_BUFFER_SIZE <= UINT16_MAX,
               "OTA buffer size must fit the HID 16-bit credit field");

/* 内部阶段仅用于任务与 USB 回调同步；系统对外只暴露 ota_in_progress。 */
typedef enum { OTA_IDLE, OTA_STARTING, OTA_RECEIVING, OTA_FINISHING, OTA_FAILED } ota_phase_t;
static ota_phase_t phase;
static TaskHandle_t ota_task_handle;
static portMUX_TYPE ota_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t receive_buffer[RECEIVER_OTA_BUFFER_SIZE];
static size_t read_index, write_index, used, credit;
static uint32_t received_size, expected_size, partition_size;
static TickType_t last_activity;

/* 只能由 OTA 任务发送，端点忙时让出 CPU；回调绝不等待 HID 或 Flash。
 * 每份 READY 只成功提交一次，避免同一额度被 PC 重复累加。 */
static esp_err_t send_status(uint8_t status, uint16_t allowance)
{
    uint8_t data[] = {status, (uint8_t)(allowance >> 8), (uint8_t)allowance};
    TickType_t start = xTaskGetTickCount();
    TickType_t next_warning = 0;
    esp_err_t rc;
    ESP_LOGI(TAG, "HID status submit: status=0x%02X credit=%u", status, (unsigned)allowance);
    do {
        rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_STATUS,
                                   data, sizeof(data));
        if (rc == ESP_OK) {
            ESP_LOGI(TAG, "HID status queued: status=0x%02X credit=%u", status, (unsigned)allowance);
            return ESP_OK;
        }
        /* 端点忙时只每秒提示一次，不在 10 ms 重试循环中刷屏。 */
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= next_warning) {
            ESP_LOGW(TAG, "HID status waiting: status=0x%02X rc=%s elapsed_ms=%" PRIu32,
                     status, esp_err_to_name(rc), (uint32_t)(elapsed * portTICK_PERIOD_MS));
            next_warning = elapsed + pdMS_TO_TICKS(1000);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    } while ((TickType_t)(xTaskGetTickCount() - start) < pdMS_TO_TICKS(OTA_TIMEOUT_MS));
    ESP_LOGE(TAG, "HID status timeout: status=0x%02X rc=%s", status, esp_err_to_name(rc));
    return rc;
}

esp_err_t receiver_ota_start(void)
{
    if (ota_task_handle == NULL) {
        ESP_LOGE(TAG, "START rejected: OTA task not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    system_state_lock();
    if (system_state_get()->ota_in_progress) {
        system_state_unlock();
        ESP_LOGW(TAG, "START rejected: OTA already in progress");
        return ESP_ERR_INVALID_STATE; /* 不重置正在写入的会话，PC 不得重复开始。 */
    }
    system_state_get()->ota_in_progress = true;
    portENTER_CRITICAL(&ota_lock);
    read_index = write_index = used = credit = 0;
    received_size = expected_size = partition_size = 0;
    last_activity = xTaskGetTickCount();
    phase = OTA_STARTING;
    portEXIT_CRITICAL(&ota_lock);
    system_state_unlock();
    ESP_LOGI(TAG, "START accepted: buffer=%u; notifying OTA task", (unsigned)RECEIVER_OTA_BUFFER_SIZE);
    xTaskNotifyGive(ota_task_handle);
    return ESP_OK;
}

esp_err_t receiver_ota_finish(uint32_t image_size)
{
    esp_err_t rc = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&ota_lock);
    if (phase == OTA_RECEIVING) {
        if (image_size == 0 || image_size > partition_size || image_size < received_size ||
            image_size - received_size > credit) {
            phase = OTA_FAILED;
            rc = ESP_ERR_INVALID_SIZE;
        } else {
            /* HID 与 CDC 是不同端点，结束命令可以先到；等总长度收齐后才能校验。 */
            expected_size = image_size;
            phase = OTA_FINISHING;
            last_activity = xTaskGetTickCount();
            rc = ESP_OK;
        }
    }
    /* 临界区内只取快照，日志放在解锁后，避免串口输出阻塞另一核。 */
    ota_phase_t current = phase;
    uint32_t received = received_size;
    size_t remaining_credit = credit;
    portEXIT_CRITICAL(&ota_lock);
    ESP_LOGI(TAG, "FINISH: image_size=%" PRIu32 " received=%" PRIu32
             " credit=%u phase=%d rc=%s", image_size, received, (unsigned)remaining_credit,
             (int)current, esp_err_to_name(rc));
    xTaskNotifyGive(ota_task_handle);
    return rc;
}

void receiver_ota_receive(const uint8_t *data, size_t length)
{
    portENTER_CRITICAL(&ota_lock);
    ota_phase_t previous = phase;
    size_t previous_credit = credit;
    size_t previous_used = used;
    if (phase == OTA_RECEIVING || phase == OTA_FINISHING) {
        if (length > credit || length > RECEIVER_OTA_BUFFER_SIZE - used ||
            length > partition_size - received_size ||
            (phase == OTA_FINISHING && length > expected_size - received_size)) {
            /* 超额数据不能静默丢弃后继续写，否则固件字节流会错位。 */
            phase = OTA_FAILED;
        } else {
            size_t first = length;
            if (first > RECEIVER_OTA_BUFFER_SIZE - write_index) {
                first = RECEIVER_OTA_BUFFER_SIZE - write_index;
            }
            memcpy(receive_buffer + write_index, data, first);
            memcpy(receive_buffer, data + first, length - first);
            write_index = (write_index + length) % RECEIVER_OTA_BUFFER_SIZE;
            used += length;
            credit -= length;
            received_size += length;
            last_activity = xTaskGetTickCount();
        }
    } else if (phase == OTA_STARTING) {
        phase = OTA_FAILED; /* 未收到 READY 就发送数据，本轮不再接受。 */
    }
    ota_phase_t current = phase;
    uint32_t total = received_size;
    size_t buffered = used;
    size_t remaining_credit = credit;
    bool log_progress = (current == OTA_RECEIVING || current == OTA_FINISHING) &&
                        (total == length || remaining_credit == 0 ||
                         (current == OTA_FINISHING && total == expected_size));
    portEXIT_CRITICAL(&ota_lock);
    /* 只记录首包、整窗/尾窗收齐和首次错误，不逐个 64 字节包打印。 */
    if (current == OTA_FAILED && previous != OTA_FAILED) {
        ESP_LOGE(TAG, "CDC RX rejected: length=%u phase=%d credit=%u buffered=%u total=%" PRIu32,
                 (unsigned)length, (int)previous, (unsigned)previous_credit,
                 (unsigned)previous_used, total);
    } else if (log_progress) {
        ESP_LOGI(TAG, "CDC RX: length=%u total=%" PRIu32 " buffered=%u credit=%u",
                 (unsigned)length, total, (unsigned)buffered, (unsigned)remaining_credit);
    }
    xTaskNotifyGive(ota_task_handle);
}

static void ota_write_task(void *arg)
{
    (void)arg;
    esp_ota_handle_t handle = 0;
    const esp_partition_t *partition = NULL;
    ESP_LOGI(TAG, "OTA task running; phases: 0=idle 1=starting 2=receiving 3=finishing 4=failed");
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        portENTER_CRITICAL(&ota_lock);
        ota_phase_t current = phase;
        size_t count = used;
        size_t allowance = credit;
        bool complete = current == OTA_FINISHING && received_size == expected_size;
        TickType_t idle = xTaskGetTickCount() - last_activity;
        uint32_t received = received_size;
        uint32_t expected = expected_size;
        portEXIT_CRITICAL(&ota_lock);
        if (current == OTA_IDLE) {
            continue;
        }

        esp_err_t rc = ESP_OK;
        if (current == OTA_STARTING) {
            partition = esp_ota_get_next_update_partition(NULL);
            if (partition != NULL) {
                ESP_LOGI(TAG, "Preparing partition: label=%s address=0x%" PRIx32 " size=%" PRIu32,
                         partition->label, partition->address, partition->size);
            } else {
                ESP_LOGE(TAG, "No OTA update partition found");
            }
            ESP_LOGI(TAG, "esp_ota_begin: erasing partition, please wait");
            rc = partition == NULL ? ESP_ERR_NOT_FOUND :
                 esp_ota_begin(partition, OTA_SIZE_UNKNOWN, &handle);
            ESP_LOGI(TAG, "esp_ota_begin returned: %s", esp_err_to_name(rc));
            if (rc == ESP_OK) {
                portENTER_CRITICAL(&ota_lock);
                /* 擦除期间若主机违规发送过 CDC，保留失败状态。 */
                if (phase == OTA_STARTING) {
                    partition_size = partition->size;
                    credit = RECEIVER_OTA_BUFFER_SIZE;
                    phase = OTA_RECEIVING;
                    last_activity = xTaskGetTickCount();
                }
                current = phase;
                portEXIT_CRITICAL(&ota_lock);
                rc = current == OTA_FAILED ? ESP_FAIL :
                     send_status(RECEIVER_HID_OTA_READY, RECEIVER_OTA_BUFFER_SIZE);
            }
        } else if (current == OTA_FAILED || idle >= pdMS_TO_TICKS(OTA_TIMEOUT_MS)) {
            ESP_LOGE(TAG, "Session stopped: phase=%d idle_ms=%" PRIu32
                     " received=%" PRIu32 " expected=%" PRIu32 " buffered=%u credit=%u",
                     (int)current, (uint32_t)(idle * portTICK_PERIOD_MS), received, expected,
                     (unsigned)count, (unsigned)allowance);
            rc = ESP_FAIL;
        } else if (allowance == 0 || complete) {
            /* 额度耗尽后 PC 必须停止；最后一窗可由结束命令提前封口。
             * 写入成功前不释放缓冲，Flash 失败时也不会覆盖尚未写入的数据。 */
            if (count != 0) { // 缓冲区内有的字节数
                ESP_LOGI(TAG, "Flash write begin: bytes=%u received=%" PRIu32,
                         (unsigned)count, received);
                rc = send_status(RECEIVER_HID_OTA_PAUSED, 0);
                while (rc == ESP_OK && count != 0) {
                    size_t chunk = RECEIVER_OTA_BUFFER_SIZE - read_index;
                    if (chunk > count) {
                        chunk = count;
                    }
                    rc = esp_ota_write(handle, receive_buffer + read_index, chunk);
                    if (rc != ESP_OK) {
                        ESP_LOGE(TAG, "esp_ota_write failed: bytes=%u rc=%s",
                                 (unsigned)chunk, esp_err_to_name(rc));
                    }
                    if (rc == ESP_OK) {
                        portENTER_CRITICAL(&ota_lock);
                        read_index = (read_index + chunk) % RECEIVER_OTA_BUFFER_SIZE;
                        used -= chunk;
                        portEXIT_CRITICAL(&ota_lock);
                        count -= chunk;
                    }
                }
                ESP_LOGI(TAG, "Flash write end: remaining=%u rc=%s", (unsigned)count, esp_err_to_name(rc));
            }
            portENTER_CRITICAL(&ota_lock);
            current = phase;
            complete = current == OTA_FINISHING && received_size == expected_size && used == 0;
            portEXIT_CRITICAL(&ota_lock);
            if (current == OTA_FAILED) {
                rc = ESP_FAIL;
            }
            if (rc == ESP_OK && complete) {
                ESP_LOGI(TAG, "esp_ota_end: validating image");
                rc = esp_ota_end(handle);
                ESP_LOGI(TAG, "esp_ota_end returned: %s", esp_err_to_name(rc));
                handle = 0; /* end 无论成功与否都释放 handle，不能再 abort。 */
                if (rc == ESP_OK) {
                    rc = esp_ota_set_boot_partition(partition);
                    ESP_LOGI(TAG, "esp_ota_set_boot_partition returned: %s", esp_err_to_name(rc));
                }
                if (rc == ESP_OK) {
                    ESP_LOGI(TAG, "OTA verified; next boot partition=%s", partition->label);
                    /* SUCCESS 先提交 HID，再留短暂时间让 PC 收到报告后自动重启。 */
                    esp_err_t status_rc = send_status(RECEIVER_HID_OTA_SUCCESS, 0);
                    if (status_rc != ESP_OK) {
                        ESP_LOGW(TAG, "OTA success report unavailable; rebooting anyway; rc=%s",
                                 esp_err_to_name(status_rc));
                    }
                    ESP_LOGI(TAG, "OTA complete; restarting in 500 ms");
                    vTaskDelay(pdMS_TO_TICKS(500));
                    esp_restart();
                    goto session_done;
                }
            } else if (rc == ESP_OK && current == OTA_RECEIVING) {
                portENTER_CRITICAL(&ota_lock);
                /* 只在整窗写完后授予下一窗，旧额度不重复发送或累加。
                 * 与 HID 结束命令并发时再次检查阶段，避免结束后新授权。 */
                if (phase == OTA_RECEIVING) {
                    credit = RECEIVER_OTA_BUFFER_SIZE;
                    last_activity = xTaskGetTickCount();
                }
                current = phase;
                portEXIT_CRITICAL(&ota_lock);
                if (current == OTA_RECEIVING) {
                    rc = send_status(RECEIVER_HID_OTA_READY, RECEIVER_OTA_BUFFER_SIZE);
                }
            }
        }
        if (rc == ESP_OK) {
            continue;
        }
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(rc));
        portENTER_CRITICAL(&ota_lock);
        phase = OTA_FAILED;
        portEXIT_CRITICAL(&ota_lock);
        if (handle != 0) {
            esp_ota_abort(handle);
            handle = 0;
        }
        send_status(RECEIVER_HID_OTA_FAILED, 0);
session_done:
        /* 完成清理后才允许下次开始；锁顺序与 start 一致。 */
        system_state_lock();
        portENTER_CRITICAL(&ota_lock);
        phase = OTA_IDLE;
        used = credit = 0;
        portEXIT_CRITICAL(&ota_lock);
        system_state_get()->ota_in_progress = false;
        system_state_unlock();
        ESP_LOGI(TAG, "Session cleanup complete; ota_in_progress=0");
    }
}

esp_err_t receiver_ota_init(void)
{
    if (ota_task_handle != NULL) {
        return ESP_OK;
    }
    esp_err_t rc = xTaskCreate(ota_write_task, "ota_write", 4096, NULL, 5, &ota_task_handle) == pdPASS
                       ? ESP_OK : ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "OTA task init: rc=%s buffer=%u", esp_err_to_name(rc),
             (unsigned)RECEIVER_OTA_BUFFER_SIZE);
    return rc;
}
