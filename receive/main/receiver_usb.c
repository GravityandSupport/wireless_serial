#include "receiver_usb.h"
#include <string.h>
#include <sys/lock.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "receiver_def.h"
#include "system_state.h"
#include "receiver_ota.h"
#include "data_relay.h"

static const char *TAG = "receiver_usb";
#define HID_RECEIVE_DATA_COUNT 6

typedef struct hid_receive_data_context {
    uint8_t data[RECEIVER_HID_REPORT_SIZE]; /* 本次接收到的数据。 */
    uint8_t length; /* 实际收到的字节数，不能使用补零后的容量判断帧完整性。 */
    uint8_t use; /* 0：空闲；1：存有尚未取走的数据；由 hid_receive_lock 保护。 */
} hid_receive_data_context;

static hid_receive_data_context hid_receive_data[HID_RECEIVE_DATA_COUNT];
static size_t hid_write_index;
static size_t hid_read_index;
static portMUX_TYPE hid_receive_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t hid_receive_task_handle;
static _lock_t hid_send_lock;

bool receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code,
                               uint8_t *data, uint8_t data_length)
{
    if (data_length > RECEIVER_HID_MAX_DATA_SIZE || (data_length != 0 && data == NULL)) {
        return false;
    }

    uint8_t report[RECEIVER_HID_REPORT_SIZE] = {
        0xAA, 0x55, (uint8_t)(function_code >> 8), (uint8_t)function_code,
        sub_function_code, data_length,
    };
    if (data_length != 0) {
        memcpy(report + RECEIVER_HID_HEADER_SIZE, data, data_length);
    }

    bool sent;
    if (!tud_hid_ready()) {
        sent = false;
    } else {
        sent = tud_hid_report(0, report, sizeof(report));
    }
    return sent;
}

static void hid_receive_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            uint8_t report[RECEIVER_HID_REPORT_SIZE];
            uint8_t length;
            portENTER_CRITICAL(&hid_receive_lock);
            hid_receive_data_context *entry = &hid_receive_data[hid_read_index];
            if (entry->use == 0) {
                portEXIT_CRITICAL(&hid_receive_lock);
                break;
            }
            length = entry->length;
            memcpy(report, entry->data, length);
            /* 先复制到任务本地，再释放槽位，后续处理不占用临界区。 */
            entry->use = 0;
            hid_read_index = (hid_read_index + 1) % HID_RECEIVE_DATA_COUNT;
            portEXIT_CRITICAL(&hid_receive_lock);

            if (length < RECEIVER_HID_HEADER_SIZE || report[0] != 0xAA || report[1] != 0x55) {
                ESP_LOGW(TAG, "Invalid HID frame header; length=%u", (unsigned)length);
                continue;
            }
            uint16_t function_code = ((uint16_t)report[2] << 8) | report[3];
            uint8_t sub_function_code = report[4];
            uint8_t data_length = report[5];
            const uint8_t *data = report + RECEIVER_HID_HEADER_SIZE;
            if (data_length > length - RECEIVER_HID_HEADER_SIZE) {
                ESP_LOGW(TAG, "Incomplete HID frame; length=%u data_length=%u",
                         (unsigned)length, (unsigned)data_length);
                continue;
            }

            switch (function_code) {
            case RECEIVER_HID_FUNC_BLE:
                switch (sub_function_code) {
                case RECEIVER_HID_SUB_BLE_SCAN: { /* PC 请求启动一次蓝牙扫描。 */
                    uint8_t status = RECEIVER_HID_SCAN_FAILED;
                    if (data_length != 0) {
                        ESP_LOGW(TAG, "BLE scan command must have no payload");
                    } else {
                        system_state_lock();
                        system_state_t *state = system_state_get();
                        if (state->scan_running) {
                            status = RECEIVER_HID_SCAN_BUSY;
                        } else if (state->ble_host_ready) {
                            status = RECEIVER_HID_SCAN_STARTED;
                        }
                        system_state_unlock();
                        if (status == RECEIVER_HID_SCAN_STARTED) {
                            bool posted = data_relay_event_push(RECEIVER_EVENT_SCAN_BLE);
                            if (posted) {
                                /* 最终启动结果由扫描模块异步回复，此处不提前报告成功。 */
                                break;
                            }
                            status = RECEIVER_HID_SCAN_FAILED;
                            ESP_LOGW(TAG, "Failed to enqueue scan event");
                        }
                    }
                    bool sent = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                        RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
                    if (!sent) {
                        ESP_LOGW(TAG, "Scan rejection reply failed");
                    }
                    break;
                }
                case RECEIVER_HID_SUB_BLE_CONNECT: { /* PC 下发待连接的 BLE 地址。 */
                    if (data_length != 7) {
                        ESP_LOGW(TAG, "BLE connection command requires 7 address bytes; received=%u",
                                 (unsigned)data_length);
                        break;
                    }
                    /* 首字节为地址类型，后六字节保持传入顺序；写完并解锁后再投递事件。 */
                    system_state_lock();
                    system_state_t *state = system_state_get();
                    state->await_ble_mac.type = data[0];
                    memcpy(state->await_ble_mac.val, data + 1, sizeof(state->await_ble_mac.val));
                    system_state_unlock();
                    if (!data_relay_event_push(RECEIVER_EVENT_CONNECT_BLE)) {
                        ESP_LOGW(TAG, "Failed to enqueue BLE connection event");
                    }
                    ESP_LOGI(TAG, "HID command: connect BLE; address bytes=%u", (unsigned)data_length);
                    ESP_LOG_BUFFER_HEXDUMP(TAG, data, data_length, ESP_LOG_INFO);
                    break;
                }
                default:
                    ESP_LOGW(TAG, "Unknown HID sub-function; function=0x%04X sub=0x%02X",
                             (unsigned)function_code, (unsigned)sub_function_code);
                    break;
                }
                break;
            case RECEIVER_HID_FUNC_WIFI:
                switch (sub_function_code) {
                case RECEIVER_HID_SUB_WIFI_AP_DEFAULT: {
                    if (data_length != 1 ||
                        (data[0] != RECEIVER_HID_AP_AUTO_CREDENTIALS &&
                         data[0] != RECEIVER_HID_AP_CUSTOM_CREDENTIALS)) {
                        ESP_LOGW(TAG, "AP credential mode requires one byte: 00 or 01");
                        break;
                    }
                    system_state_lock();
                    system_state_get()->use_custom_wifi_credentials =
                        data[0] == RECEIVER_HID_AP_CUSTOM_CREDENTIALS;
                    system_state_unlock();
                    /* 只更新下一次 AP 启动的模式，不在 HID 接收任务中执行 Wi-Fi 启停。 */
                    break;
                }
                case RECEIVER_HID_SUB_WIFI_SET_SSID: {
                    if (data_length == 0 || data_length > WIFI_SSID_MAX ||
                        memchr(data, '\0', data_length) != NULL) {
                        ESP_LOGW(TAG, "Invalid AP SSID length or embedded NUL");
                        break;
                    }
                    system_state_lock();
                    system_state_t *state = system_state_get();
                    memcpy(state->ssid, data, data_length);
                    state->ssid[data_length] = '\0';
                    system_state_unlock();
                    break;
                }
                case RECEIVER_HID_SUB_WIFI_SET_PASS: {
                    if ((data_length != 0 && (data_length < 8 || data_length > RECEIVER_HID_MAX_DATA_SIZE)) ||
                        memchr(data, '\0', data_length) != NULL) {
                        ESP_LOGW(TAG, "Invalid AP password length or embedded NUL");
                        break;
                    }
                    system_state_lock();
                    system_state_t *state = system_state_get();
                    /* 清除旧密码尾部；允许零长度配置，表示开放 AP。 */
                    memset(state->pass, 0, sizeof(state->pass));
                    memcpy(state->pass, data, data_length);
                    system_state_unlock();
                    break;
                }
                default:
                    ESP_LOGW(TAG, "Unknown AP configuration sub-function: 0x%02X", (unsigned)sub_function_code);
                    break;
                }
                break;
            case RECEIVER_HID_FUNC_OTA:
                ESP_LOGI(TAG, "OTA HID dispatch: sub=0x%02X payload_length=%u",
                         sub_function_code, (unsigned)data_length);
                switch (sub_function_code) {
                case RECEIVER_HID_SUB_OTA_START: {
                    esp_err_t rc = data_length == 0 ? receiver_ota_start() : ESP_ERR_INVALID_ARG;
                    ESP_LOGI(TAG, "OTA START dispatch returned: %s", esp_err_to_name(rc));
                    if (rc != ESP_OK) {
                        uint8_t reply[] = {rc == ESP_ERR_INVALID_STATE ? RECEIVER_HID_OTA_BUSY :
                                           RECEIVER_HID_OTA_FAILED, 0, 0};
                        bool reply_sent = receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA,
                                              RECEIVER_HID_SUB_OTA_STATUS, reply, sizeof(reply));
                        ESP_LOGW(TAG, "OTA START rejection reply submitted=%u", (unsigned)reply_sent);
                    }
                    break;
                }
                case RECEIVER_HID_SUB_OTA_FINISH:
                    if (data_length != 4) {
                        ESP_LOGW(TAG, "OTA finish requires 4-byte image size");
                        break;
                    }
                    /* 按字节解码，避免未对齐访问及 CPU 字节序影响。 */
                    if (receiver_ota_finish(((uint32_t)data[0] << 24) |
                                            ((uint32_t)data[1] << 16) |
                                            ((uint32_t)data[2] << 8) | data[3]) != ESP_OK) {
                        ESP_LOGW(TAG, "OTA finish rejected");
                    }
                    break;
                default:
                    ESP_LOGW(TAG, "Unknown OTA command: 0x%02X", sub_function_code);
                    break;
                }
                break;
            default:
                ESP_LOGW(TAG, "Unknown HID command; function=0x%04X", (unsigned)function_code);
                break;
            }
        }
    }
}

/* Vendor page 0xFF00, usage 1; 64-byte input/output, no Report ID.
 * Host HID APIs may require a leading zero ID byte before the payload.
 */
static const uint8_t report_descriptor[] = {
    0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, RECEIVER_HID_REPORT_SIZE,
    0x09, 0x01, 0x81, 0x02,
    0x09, 0x02, 0x91, 0x02, 0xC0,
};

static const char *strings[] = {
    (const char[]){0x09, 0x04}, "Espressif", "Wireless Serial Receiver",
    "receiver-test", "CDC-ACM", "Custom HID",
};

static const uint8_t configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0,
                         TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_HID_INOUT_DESC_LEN,
                         0, 100),
    TUD_CDC_DESCRIPTOR(0, 4, 0x81, 8, 0x02, 0x82, 64),
    TUD_HID_INOUT_DESCRIPTOR(2, 5, HID_ITF_PROTOCOL_NONE,
                            sizeof(report_descriptor), 0x03, 0x83, RECEIVER_HID_REPORT_SIZE, 10),
};

const uint8_t *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return report_descriptor;
}

//  当 USB 主机发送 GET_REPORT 控制请求，要求设备返回某个特定的 HID 报告时，此回调被触发。
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                              hid_report_type_t report_type, uint8_t *buffer,
                              uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0; /* Verification only: no input report available. */
}

// 当 USB 主机向设备发送 SET_REPORT 控制请求，或者通过中断 OUT 端点发来数据时，TinyUSB 会调用此回调。
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, const uint8_t *buffer,
                           uint16_t bufsize)
{
    /* Handles interrupt OUT and control SET_REPORT output transfers. */
    if (instance != 0 || report_id != 0 ||
        (report_type != HID_REPORT_TYPE_OUTPUT && report_type != HID_REPORT_TYPE_INVALID)) {
        return;
    }
    if (buffer == NULL || bufsize == 0 || bufsize > RECEIVER_HID_REPORT_SIZE) {
        ESP_LOGW(TAG, "Invalid HID report size: %u", (unsigned)bufsize);
        return;
    }

    data_relay_hid_push(buffer, bufsize);
}

static void cdc_rx(int itf, cdcacm_event_t *event)
{
    (void)event;
    uint8_t buffer[64];
    size_t size;
    /* 回调只复制并唤醒任务，不能在 TinyUSB 任务里擦除/写入 Flash 或等待流控。 */
    while (tinyusb_cdcacm_read(itf, buffer, sizeof(buffer), &size) == ESP_OK && size > 0) {
        system_state_lock();
        bool ota = system_state_get()->ota_in_progress;
        system_state_unlock();
        if (ota) {
            receiver_ota_receive(buffer, size);
            continue;
        }

        data_relay_cdc_push(buffer, size);
    }
}

static const char hello_logo[] = {
    "\n\n"
    "              #########         #########   ##############################   #########                        #########                        #####################  \n"
    "             #########         #########   ##############################   #########                        #########                        #####################  \n"
    "            #########         #########   ##############################   #########                        #########                        #####################  \n"
    "           #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "          #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "         #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "        ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "       ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "      ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "     #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "    #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "   #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "  #########         #########   ##############################   ##############################   ##############################   #####################  \n"
    " #########         #########   ##############################   ##############################   ##############################   #####################  \n"
    "#########         #########   ##############################   ##############################   ##############################   #####################  \n"
};

static void on_line_state_changed(int itf, cdcacm_event_t *event)
{
    if (event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }
    bool dtr = event->line_state_changed_data.dtr;
    bool rts = event->line_state_changed_data.rts;
    system_state_lock();
    system_state_t *state = system_state_get();
    bool line_state_changed = state->dtr_state != dtr || state->rts_state != rts;
    state->dtr_state = dtr;
    state->rts_state = rts;
    system_state_unlock();
    /* 状态变化后直接处理；图案仅复制入队，由 CDC 发送线程异步发送。 */
    if (line_state_changed) {
        ESP_LOGI(TAG, "CDC line state changed: DTR=%d RTS=%d", dtr, rts);
        if (dtr) {
            /* 不包含结尾 NUL，回调不等待 USB 发送完成。 */
            if (!data_relay_udp_push((const uint8_t *)hello_logo, sizeof(hello_logo) - 1)) {
                ESP_LOGW(TAG, "CDC logo enqueue failed");
            }
        }
    }
}

static void on_line_coding_changed(int itf, cdcacm_event_t *event)
{
    if (event == NULL || event->type != CDC_EVENT_LINE_CODING_CHANGED ||
        event->line_coding_changed_data.p_line_coding == NULL) {
        return;
    }
    cdc_line_coding_t const *line_coding = event->line_coding_changed_data.p_line_coding;
    // 协议沿用 CDC 编码，回调中仅保存同一份完整快照；无效参数不覆盖上一次配置。
    if (line_coding->bit_rate == 0 || line_coding->data_bits < 5 || line_coding->data_bits > 8 ||
        line_coding->stop_bits > BLE_CONFIG_STOP_BITS_2 || line_coding->parity > BLE_CONFIG_PARITY_SPACE) {
        ESP_LOGW(TAG, "Unsupported CDC line coding; port=%d", itf);
        return;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    const bool changed = state->baud_rate != line_coding->bit_rate ||
                         state->data_bits != line_coding->data_bits ||
                         state->stop_bits != line_coding->stop_bits || state->parity != line_coding->parity;
    state->baud_rate = line_coding->bit_rate;
    state->data_bits = line_coding->data_bits;
    state->stop_bits = line_coding->stop_bits;
    state->parity = line_coding->parity;
    system_state_unlock();
    // 同步 BLE 写入可能等待回调，交给事件线程调用 receiver_send_uart_config，避免阻塞 USB 服务。
    if (changed && !data_relay_event_push(RECEIVER_EVENT_SEND_UART_CONFIG)) {
        ESP_LOGW(TAG, "CDC UART configuration event queue full");
    }
}

esp_err_t receiver_usb_init(void)
{
    esp_err_t ota_rc = receiver_ota_init();
    if (ota_rc != ESP_OK) {
        return ota_rc;
    }
    /* 必须在安装 USB 驱动前创建任务，确保首个 OUT 报告也能被通知处理。 */
    if (hid_receive_task_handle != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(hid_receive_task, "hid_receive", 4096, NULL, 5,
                    &hid_receive_task_handle) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    const tinyusb_config_t config = {
        .device_descriptor = NULL,
        .string_descriptor = strings,
        .string_descriptor_count = sizeof(strings) / sizeof(strings[0]),
        .external_phy = false,
        .configuration_descriptor = configuration_descriptor,
    };
    esp_err_t ret = tinyusb_driver_install(&config);
    if (ret != ESP_OK) {
        vTaskDelete(hid_receive_task_handle);
        hid_receive_task_handle = NULL;
        return ret;
    }
    const tinyusb_config_cdcacm_t cdc = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = cdc_rx,
        .callback_line_state_changed = on_line_state_changed,
        .callback_line_coding_changed = on_line_coding_changed,
    };
    ret = tusb_cdc_acm_init(&cdc);
    if (ret != ESP_OK) {
        tinyusb_driver_uninstall();
        return ret;
    }
    ESP_LOGI(TAG, "USB CDC-ACM + custom HID initialized");
    return ESP_OK;
}
