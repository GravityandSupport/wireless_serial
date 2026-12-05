#include "receiver_scan.h"
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "receiver_connect.h"
#include "receiver_usb.h"

static const char *TAG = "receiver_scan";
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x81, 0x7d, 0x20, 0xb4, 0x91, 0x63, 0x46, 0xa2,
    0x9e, 0x70, 0xa1, 0x65, 0x01, 0x00, 0x55, 0x57);
static const char target_device_name[] = "esp_t";
static struct ble_npl_event scan_event;
static uint32_t scan_duration_ms;

static void start_scan(struct ble_npl_event *event);
static int scan_gap_event(struct ble_gap_event *event, void *arg);

#define PEER_ADDR_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define PEER_ADDR_ARGS(addr) (addr)->val[5], (addr)->val[4], (addr)->val[3], \
                             (addr)->val[2], (addr)->val[1], (addr)->val[0]

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool same_address(const ble_addr_t *a, const ble_addr_t *b)
{
    return a->type == b->type && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

void receiver_scan_init(void)
{
    ble_npl_event_init(&scan_event, start_scan, NULL);
}

int ble_scan_once(uint32_t duration_ms)
{
    if (duration_ms == 0 || duration_ms >= BLE_HS_FOREVER) {
        return BLE_HS_EINVAL;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    if (!state->ble_host_ready) {
        system_state_unlock();
        return BLE_HS_ENOTSYNCED;
    }
    if (state->scan_running || state->ble_connecting || state->ble_connected) {
        system_state_unlock();
        return BLE_HS_EBUSY;
    }
    state->scan_running = true;
    scan_duration_ms = duration_ms;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &scan_event);
    system_state_unlock();
    return 0;
}

const receiver_sender_t *receiver_find_sender(const ble_addr_t *address)
{
    if (address == NULL) {
        return NULL;
    }

    const receiver_sender_t *sender = NULL;
    system_state_lock();
    system_state_t *state = system_state_get();
    for (size_t i = 0; i < state->sender_count; ++i) {
        if (same_address(&state->senders[i].address, address)) {
            sender = &state->senders[i];
            break;
        }
    }
    system_state_unlock();
    return sender;
}

/* 仅在复制列表时持锁，调用者拿到快照后可在其他任务中安全处理。 */
size_t receiver_senders_snapshot(receiver_sender_t *out, size_t capacity)
{
    if (out == NULL || capacity == 0) {
        return 0;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    size_t count = state->sender_count < capacity ? state->sender_count : capacity;
    memcpy(out, state->senders, count * sizeof(*out));
    system_state_unlock();
    return count;
}

/* Deduplicate by address and address type; retain existing entries when full. */
static void save_sender(const receiver_sender_t *sender)
{
    int64_t verified_ms = now_ms();
    bool added = false;
    size_t index;
    system_state_lock();
    system_state_t *state = system_state_get();
    for (index = 0; index < state->sender_count; ++index) {
        if (same_address(&state->senders[index].address, &sender->address)) {
            break;
        }
    }
    if (index < RECEIVER_MAX_SENDERS) {
        added = index == state->sender_count;
        if (added) {
            ++state->sender_count;
        }
        uint32_t reports = added ? 0 : state->senders[index].reports;
        state->senders[index] = *sender;
        state->senders[index].reports = reports + 1;
        state->senders[index].last_verified_ms = verified_ms;
    }
    system_state_unlock();
    if (index == RECEIVER_MAX_SENDERS) {
        ESP_LOGW(TAG, "Sender list full; ignoring new sender");
    } else {
        ESP_LOGI(TAG, "%s sender[%u] %02x:%02x:%02x:%02x:%02x:%02x type=%u RSSI=%d",
                 added ? "Added" : "Verified", (unsigned)index,
                 sender->address.val[5], sender->address.val[4],
                 sender->address.val[3], sender->address.val[2],
                 sender->address.val[1], sender->address.val[0],
                 sender->address.type, sender->rssi);

        /* 新增和更新都已成功存储；解锁后上报，避免 USB 操作占用系统状态锁。
         * 显式序列化 addr：地址类型 1 字节 + val[0..5]（NimBLE 顺序），不发送结构体填充。
         * 上报子功能码为 02；数据长度 07 由统一发送接口填写。
         */
        uint8_t address[1 + sizeof(sender->address.val)];
        address[0] = sender->address.type;
        memcpy(address + 1, sender->address.val, sizeof(sender->address.val));
        esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                            RECEIVER_HID_SUB_BLE_DEVICE_FOUND,
                                            address, sizeof(address));
        if (rc != ESP_OK) {
            /* HID 提交失败不回滚已保存的扫描结果。 */
            ESP_LOGW(TAG, "Stored sender HID report failed; rc=%s", esp_err_to_name(rc));
        }
    }
}

static void inspect_advertisement(const struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    int parse_rc = ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);
    if (parse_rc != 0) {
        ESP_LOGD(TAG, "Advertisement parse failed; peer=" PEER_ADDR_FMT " rc=%d",
                 PEER_ADDR_ARGS(&disc->addr), parse_rc);
        return;
    }
    /* 逐包日志使用 DEBUG，默认 INFO 只输出匹配设备及扫描状态。 */
    ESP_LOGD(TAG, "Scan report; peer=" PEER_ADDR_FMT " addr_type=%u event_type=%u RSSI=%d name=%.*s",
             PEER_ADDR_ARGS(&disc->addr), disc->addr.type, disc->event_type, disc->rssi,
             fields.name != NULL ? fields.name_len : 0,
             fields.name != NULL ? (const char *)fields.name : "");

    if (fields.name == NULL ||
        fields.name_len != sizeof(target_device_name) - 1 ||
        memcmp(fields.name, target_device_name, sizeof(target_device_name) - 1) != 0) {
        return;
    }
    bool uuid_matches = false;
    for (uint8_t i = 0; i < fields.num_uuids128; ++i) {
        if (ble_uuid_cmp(&fields.uuids128[i].u, &service_uuid.u) == 0) {
            uuid_matches = true;
            break;
        }
    }
    if (!uuid_matches) {
        return;
    }
    receiver_sender_t sender = {0};
    sender.address = disc->addr;
    sender.rssi = disc->rssi;
    memcpy(sender.name, fields.name, fields.name_len);
    sender.last_seen_ms = now_ms();
    save_sender(&sender);
}

static void start_scan(struct ble_npl_event *event)
{
    (void)event;
    uint32_t duration_ms;
    system_state_lock();
    system_state_t *state = system_state_get();
    /* 主机重置会撤销已入队的扫描请求。 */
    if (!state->ble_host_ready || !state->scan_running) {
        scan_duration_ms = 0;
        system_state_unlock();
        return;
    }
    duration_ms = scan_duration_ms;
    /* 实际开始扫描前清空上一轮结果。 */
    memset(state->senders, 0, sizeof(state->senders));
    state->sender_count = 0;
    scan_duration_ms = 0;
    system_state_unlock();

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        struct ble_gap_disc_params params = {0};
        params.passive = 1;
        params.filter_duplicates = 1;
        ESP_LOGI(TAG, "Starting passive scan; duration=%lu ms filter_duplicates=1",
                 (unsigned long)duration_ms);
        rc = ble_gap_disc(own_addr_type, (int32_t)duration_ms, &params, scan_gap_event, NULL);
    }
    if (rc != 0) {
        system_state_lock();
        system_state_get()->scan_running = false;
        system_state_unlock();
        ESP_LOGW(TAG, "Scan start failed; rc=%d; waiting for manual request", rc);
    }
    /* ble_scan_once 成功只表示入队；以地址推断和 ble_gap_disc 的实际结果回复 PC。 */
    uint8_t status = rc == 0 ? RECEIVER_HID_SCAN_STARTED : RECEIVER_HID_SCAN_FAILED;
    esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                             RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
    if (send_rc != ESP_OK) {
        ESP_LOGW(TAG, "Scan start reply failed; rc=%s", esp_err_to_name(send_rc));
    }
}

static int scan_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        inspect_advertisement(&event->disc);
        break;
    case BLE_GAP_EVENT_DISC_COMPLETE: {
        system_state_lock();
        system_state_get()->scan_running = false;
        size_t count = system_state_get()->sender_count;
        system_state_unlock();
        ESP_LOGI(TAG, "Scan completed; reason=%d senders=%u",
                 event->disc_complete.reason, (unsigned)count);
        uint8_t status = RECEIVER_HID_SCAN_COMPLETED;
        esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                 RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
        if (send_rc != ESP_OK) {
            ESP_LOGW(TAG, "Scan completion reply failed; rc=%s", esp_err_to_name(send_rc));
        }
        break;
    }
    default:
        break;
    }
    return 0;
}
