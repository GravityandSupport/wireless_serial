#include "receiver_scan.h"
#include <string.h>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include "safe_thread.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "receiver_connect.h"
extern "C" {
#include "receiver_usb.h"
}

static const char *TAG = "receiver_scan";
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x81, 0x7d, 0x20, 0xb4, 0x91, 0x63, 0x46, 0xa2,
    0x9e, 0x70, 0xa1, 0x65, 0x01, 0x00, 0x55, 0x57);
static const char target_device_name[] = "esp_t";

static int scan_gap_event(struct ble_gap_event *event, void *arg);

#define PEER_ADDR_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define PEER_ADDR_ARGS(addr) (addr)->val[5], (addr)->val[4], (addr)->val[3], \
                             (addr)->val[2], (addr)->val[1], (addr)->val[0]

static std::vector<ble_addr_t> ble_device_list;

static std::mutex scan_mutex;
static std::condition_variable scan_cv;
static bool scan_requested = false;
static SafeThread scan_thread;

static bool same_address(const ble_addr_t *a, const ble_addr_t *b)
{
    return a->type == b->type && memcmp(a->val, b->val, sizeof(a->val)) == 0;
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
    ESP_LOGI(TAG, "Scan report; peer=" PEER_ADDR_FMT " addr_type=%u event_type=%u RSSI=%d name=%.*s",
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
    // 按值保存地址，广播回调返回后不依赖 disc 的生命周期。
    ble_device_list.push_back(disc->addr);

    // 显式打包类型和原始 MAC，避免结构体填充影响协议，不反转地址字节。
    uint8_t address[1 + sizeof(disc->addr.val)];
    address[0] = disc->addr.type;
    memcpy(address + 1, disc->addr.val, sizeof(disc->addr.val));
    receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                            RECEIVER_HID_SUB_BLE_DEVICE_FOUND,
                                            address, sizeof(address));
}

static int scan_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        inspect_advertisement(&event->disc);
        break;
    case BLE_GAP_EVENT_DISC_COMPLETE: {
        ESP_LOGI(TAG, "Scan completed; reason=%d senders=%u",
                 event->disc_complete.reason, (unsigned)ble_device_list.size());
        uint8_t status = RECEIVER_HID_SCAN_COMPLETED;
        receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
        break;
    }
    default:
        break;
    }
    return 0;
}

static int ble_scan_once(uint32_t duration_ms)
{
    if (duration_ms == 0 || duration_ms >= BLE_HS_FOREVER) {
        return BLE_HS_EINVAL;
    }
    // 每次扫描请求清除上一轮地址，保持用户指定的按轮保存逻辑。
    ble_device_list.clear();
    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        struct ble_gap_disc_params params = {};
        params.passive = 1;
        params.filter_duplicates = 1;
        ESP_LOGI(TAG, "Starting passive scan; duration=%lu ms filter_duplicates=1",
                 (unsigned long)duration_ms);
        rc = ble_gap_disc(own_addr_type, (int32_t)duration_ms, &params, scan_gap_event, NULL);
    }
    return rc;
}

static void scan_task(void)
{
    while (scan_thread.isRunning()) {
        std::unique_lock<std::mutex> lock(scan_mutex);
        // 保存手动请求，避免通知早于等待时丢失；谓词同时过滤条件变量的虚假唤醒。
        bool should_scan = scan_cv.wait_for(lock, std::chrono::seconds(30), [] { return scan_requested; });
        scan_requested = false;
        lock.unlock();
        if (!scan_thread.isRunning()) break;

        // 只有超时路径检查连接句柄，手动唤醒始终尝试扫描。
        if (!should_scan) {
            system_state_lock();
            should_scan = system_state_get()->ble_conn_handle == BLE_HS_CONN_HANDLE_NONE;
            system_state_unlock();
        }
        if (!should_scan) continue;

        const int rc = ble_scan_once(2500);
        uint8_t status = rc == 0 ? RECEIVER_HID_SCAN_STARTED : RECEIVER_HID_SCAN_FAILED;
        receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
    }
}

extern "C" void receiver_scan_init(void)
{
    if (scan_thread.isRunning()) return;
    scan_thread.set_callback(scan_task);
    scan_thread.start("ble_scan");
}

extern "C" void receiver_scan_request(void)
{
    {
        std::lock_guard<std::mutex> lock(scan_mutex);
        scan_requested = true;
    }
    scan_cv.notify_one();
}
