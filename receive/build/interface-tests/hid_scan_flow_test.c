
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#define ESP_OK 0
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define BLE_HS_FOREVER UINT32_MAX
#define BLE_HS_EINVAL 1
#define BLE_HS_ENOTSYNCED 2
#define BLE_HS_EBUSY 3
#define RECEIVER_EVENT_SCAN_BLE 16
typedef int esp_err_t;
typedef struct { bool ble_host_ready,scan_running,scan_pending,ble_connecting,ble_connected; int senders[32]; size_t sender_count; } system_state_t;
static system_state_t state;
static unsigned depth,tx_count,post_count,disc_count;
static int post_rc,disc_rc,infer_rc;
static uint8_t last_status;
static uint32_t scan_duration_ms;
struct ble_npl_event { int unused; };
static struct ble_npl_event scan_event;
struct ble_gap_disc_params { int passive,filter_duplicates; };
static void system_state_lock(void) { assert(depth++==0); }
static void system_state_unlock(void) { assert(depth--==1); }
static system_state_t *system_state_get(void) { assert(depth==1); return &state; }
static esp_err_t receiver_events_post(unsigned bits) { assert(depth==0 && bits==RECEIVER_EVENT_SCAN_BLE); ++post_count; return post_rc; }
static esp_err_t receiver_usb_send_hid(uint16_t function,uint8_t sub,uint8_t *data,uint8_t size) { assert(depth==0 && function==0x2001 && sub==1 && size==1); last_status=data[0]; ++tx_count; return 0; }
static void *nimble_port_get_dflt_eventq(void) { return NULL; }
static void ble_npl_eventq_put(void *queue,struct ble_npl_event *event) { assert(depth==1 && event==&scan_event); }
static int ble_hs_id_infer_auto(int unused,uint8_t *type) { *type=0; return infer_rc; }
static int scan_gap_event(void *event,void *arg) { return 0; }
static int ble_gap_disc(uint8_t type,int32_t duration,struct ble_gap_disc_params *params,int (*cb)(void *,void *),void *arg) { assert(depth==0 && duration==5000 && params->passive && params->filter_duplicates); ++disc_count; return disc_rc; }
#define RECEIVER_HID_REPORT_SIZE 64 /* 固定 HID 报告字节数，无 Report ID；有效帧后的字节补零。 */
#define RECEIVER_HID_HEADER_SIZE 6  /* 帧头 2 + 主功能码 2 + 子功能码 1 + 数据长度 1。 */
#define RECEIVER_HID_MAX_DATA_SIZE (RECEIVER_HID_REPORT_SIZE - RECEIVER_HID_HEADER_SIZE) /* 单帧最多 58 字节数据。 */
#define RECEIVER_HID_FUNC_BLE 0x2001
#define RECEIVER_HID_SUB_BLE_SCAN 0x01
#define RECEIVER_HID_SCAN_STARTED 0x00   /* 扫描已实际启动。 */
#define RECEIVER_HID_SCAN_COMPLETED 0x01 /* 扫描完成。 */
#define RECEIVER_HID_SCAN_BUSY 0x02      /* 扫描事件已排队或正在扫描，拒绝重复启动。 */
#define RECEIVER_HID_SCAN_FAILED 0x03    /* 状态不允许、事件投递失败或扫描启动失败。 */
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02
#define RECEIVER_HID_FUNC_WIFI 0x2002
#define RECEIVER_HID_SUB_WIFI_AP_STARTED 0x01
#define RECEIVER_HID_SUB_WIFI_DEVICE_CONNECTED 0x02
static void dispatch_scan(uint8_t data_length) { do {
 /* PC 请求启动一次蓝牙扫描。 */
                    uint8_t status = RECEIVER_HID_SCAN_FAILED;
                    if (data_length != 0) {
                        ESP_LOGW(TAG, "BLE scan command must have no payload");
                    } else {
                        system_state_lock();
                        system_state_t *state = system_state_get();
                        if (state->scan_running || state->scan_pending) {
                            status = RECEIVER_HID_SCAN_BUSY;
                        } else if (state->ble_host_ready && !state->ble_connecting && !state->ble_connected) {
                            /* 先预留请求，再投递事件，避免事件尚未消费时重复命令被合并。 */
                            state->scan_pending = true;
                            status = RECEIVER_HID_SCAN_STARTED;
                        }
                        system_state_unlock();
                        if (status == RECEIVER_HID_SCAN_STARTED) {
                            esp_err_t rc = receiver_events_post(RECEIVER_EVENT_SCAN_BLE);
                            if (rc == ESP_OK) {
                                /* 最终启动结果由扫描模块异步回复，此处不提前报告成功。 */
                                break;
                            }
                            system_state_lock();
                            system_state_get()->scan_pending = false;
                            system_state_unlock();
                            status = RECEIVER_HID_SCAN_FAILED;
                            ESP_LOGW(TAG, "Scan event post failed; rc=%s", esp_err_to_name(rc));
                        }
                    }
                    esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                        RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
                    if (rc != ESP_OK) {
                        ESP_LOGW(TAG, "Scan rejection reply failed; rc=%s", esp_err_to_name(rc));
                    }
                    break;
                
} while (0); }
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
    /* 持锁将 HID 事件预留原子地交接为扫描中，避免重复命令穿过两个状态之间。 */
    state->scan_pending = false;
    scan_duration_ms = duration_ms;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &scan_event);
    system_state_unlock();
    return 0;
}
static void handle_scan_ble(void)
{
    int rc = ble_scan_once(5000);
    if (rc != 0) {
        /* 入队失败由本层回复；入队成功不代表 ble_gap_disc 已启动，不能提前回复 00。 */
        system_state_lock();
        system_state_get()->scan_pending = false;
        system_state_unlock();
        uint8_t status = RECEIVER_HID_SCAN_FAILED;
        esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                 RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
        ESP_LOGW(TAG, "Scan request failed; rc=%d HID reply=%s", rc, esp_err_to_name(send_rc));
    }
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
        uint8_t status = RECEIVER_HID_SCAN_FAILED;
        esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                 RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
        if (send_rc != ESP_OK) {
            ESP_LOGW(TAG, "Cancelled scan reply failed; rc=%s", esp_err_to_name(send_rc));
        }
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
static void reset(void) { memset(&state,0,sizeof(state)); state.ble_host_ready=true; tx_count=post_count=disc_count=depth=0; post_rc=disc_rc=infer_rc=0; last_status=255; }
int main(void) {
    reset(); dispatch_scan(0); assert(tx_count==0 && post_count==1 && state.scan_pending);
    dispatch_scan(0); assert(tx_count==1 && last_status==2 && post_count==1);
    handle_scan_ble(); assert(!state.scan_pending && state.scan_running && tx_count==1);
    start_scan(NULL); assert(tx_count==2 && last_status==0 && disc_count==1);
    dispatch_scan(0); assert(tx_count==3 && last_status==2);
    reset(); state.ble_host_ready=false; dispatch_scan(0); assert(last_status==3 && post_count==0);
    reset(); state.ble_connecting=true; dispatch_scan(0); assert(last_status==3 && post_count==0);
    reset(); state.ble_connected=true; dispatch_scan(0); assert(last_status==3 && post_count==0);
    reset(); dispatch_scan(1); assert(last_status==3 && post_count==0);
    reset(); post_rc=1; dispatch_scan(0); assert(last_status==3 && !state.scan_pending);
    reset(); state.scan_pending=true; state.ble_host_ready=false; handle_scan_ble(); assert(last_status==3 && !state.scan_pending && !state.scan_running);
    reset(); dispatch_scan(0); handle_scan_ble(); disc_rc=5; start_scan(NULL); assert(last_status==3 && !state.scan_running && !state.scan_pending);
    reset(); dispatch_scan(0); handle_scan_ble(); infer_rc=5; start_scan(NULL); assert(last_status==3 && disc_count==0 && !state.scan_running);
    reset(); dispatch_scan(0); handle_scan_ble(); state.ble_host_ready=false; state.scan_running=false; start_scan(NULL); assert(last_status==3 && disc_count==0);
    reset(); assert(ble_scan_once(0)==BLE_HS_EINVAL && !state.scan_running);
    assert(depth==0); puts("PASS: HID scan state checks, pending deduplication, event handoff, actual GAP success/failure, cancellation and invalid duration"); return 0;
}
