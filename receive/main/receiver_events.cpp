#include "receiver_events.h"
#include <string.h>
#include <stdio.h>
#include <chrono>
#include "KeyWaitQueue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "host/ble_hs.h"
#include "receiver_connect.h"
#include "receiver_scan.h"
#include "receiver_send.h"
#include "data_relay.h"
#include "receiver_def.h"
extern "C" {
#include "receiver_usb.h"
}
#include "system_state.h"
#include "wifi_ap.h"
#include "esp_random.h"
#include "esp_wifi.h"

static const char *TAG = "receiver_events";
static EventGroupHandle_t event_group;
static EventBits_t handled_events;

static bool send_ble_value(const char *name, uint16_t handle, const char *value)
{
    /* 新接口内部等待写入结果，直接使用布尔返回值，不再重复等待旧上下文。 */
    if (!receiver_ble_send_data(handle, value, (uint16_t)strlen(value))) {
        ESP_LOGW(TAG, "%s write failed", name);
        return false;
    }
    ESP_LOGI(TAG, "%s write succeeded", name);
    return true;
}

/* 首次使用时生成四位端口，后续复用；不因重复下发更换已由 UDP 监听的端口。 */
static uint16_t ensure_local_port(void)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (state->local_port == 0) {
        state->local_port = (uint16_t)(1000 + esp_random() % 9000);
    }
    uint16_t port = state->local_port;
    system_state_unlock();
    return port;
}

static void handle_send_local_endpoint(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    uint16_t ipv4_handle = state->ble_ipv4_handle;
    uint16_t port_handle = state->ble_port_handle;
    system_state_unlock();
    if (ipv4_handle == 0 || port_handle == 0) {
        ESP_LOGW(TAG, "Local endpoint write skipped; BLE is not ready");
        return;
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif == NULL || !esp_netif_is_netif_up(netif)) {
        ESP_LOGW(TAG, "Local endpoint write skipped; AP interface is not up");
        return;
    }
    esp_err_t err = esp_netif_get_ip_info(netif, &ip_info);
    if (err != ESP_OK || ip_info.ip.addr == 0) {
        ESP_LOGW(TAG, "Local endpoint write skipped; AP IPv4 unavailable; rc=%d", err);
        return;
    }
    char ipv4[16];
    char port[6];
    /* 首次端点下发可能早于 UDP 初始化，先生成端口，避免发送 0 被对端拒绝。 */
    uint16_t local_port = ensure_local_port();
    snprintf(ipv4, sizeof(ipv4), IPSTR, IP2STR(&ip_info.ip));
    snprintf(port, sizeof(port), "%u", (unsigned)local_port);
    if (!send_ble_value("IPv4", ipv4_handle, ipv4)) {
        return;
    }

    if (!send_ble_value("Port", port_handle, port)) {
        return;
    }
}

// ======================================================================

static void handle_start_udp(void)
{
    ensure_local_port();
    char remote_ip[sizeof(((system_state_t *)0)->remote_ip)];
    system_state_lock();
    const system_state_t *state = system_state_get();
    uint16_t local_port = state->local_port;
    uint16_t remote_port = state->remote_port;
    memcpy(remote_ip, state->remote_ip, sizeof(remote_ip));
    system_state_unlock();
    remote_ip[sizeof(remote_ip) - 1] = '\0';

    ESP_LOGI(TAG, "Start UDP; local_port=%u remote=%s:%u",
             (unsigned)local_port, remote_ip, (unsigned)remote_port);
    /* 状态中没有本地 IP，监听所有网卡；初始化会等待旧线程退出，不能持有状态锁调用。 */
    if (!data_relay_udp_init("0.0.0.0", local_port, remote_ip, remote_port)) {
        ESP_LOGE(TAG, "Failed to initialize data relay; local_port=%u remote=%s:%u",
                 (unsigned)local_port, remote_ip, (unsigned)remote_port);
    }
}

static void handle_connect_ble(void)
{
    system_state_lock();
    ble_addr_t address = system_state_get()->await_ble_mac;
    system_state_unlock();

    int rc = receiver_connect_device(&address);
    /* 根据 rc 上报请求失败；实际连接结果仍由连接回调异步上报。 */
    if (rc != 0) {
        ESP_LOGW(TAG, "BLE connection request failed; rc=%d", rc);
        uint8_t status = RECEIVER_HID_CONNECT_FAILED; /* 连接请求失败，使用连接状态宏。 */
        receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_CONNECT_RESULT, &status, 1);
    }
}

static void handle_scan_ble(void)
{
    int rc = ble_scan_once(2500);
    uint8_t status = rc == 0 ? RECEIVER_HID_SCAN_STARTED : RECEIVER_HID_SCAN_FAILED;
    receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                             RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
}

const char hello_logo[] = {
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

static void handle_cdc_dtr_rts_changed(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    bool dtr = state->dtr_state;
    bool rts = state->rts_state;
    system_state_unlock();
    ESP_LOGI(TAG, "USB CDC DTR/RTS changed; DTR=%u RTS=%u", (unsigned)dtr, (unsigned)rts);
    if(dtr){
        /* 只复制图案正文入队，不包含结尾 NUL；由 CDC 发送线程异步发送，不阻塞事件任务。 */
        if (!data_relay_udp_push((const uint8_t *)hello_logo, strlen(hello_logo))) {
            ESP_LOGW(TAG, "CDC logo enqueue failed");
        }
    }
}

/* 新业务在此注册，不需要修改事件任务的等待和分发逻辑。 */
static const struct {
    EventBits_t event;
    void (*handler)(void);
} event_handlers[] = {
    /* 旧模块已移除，兼容消费尚在投递的端点刷新事件，不执行操作。 */
    {RECEIVER_EVENT_UPDATE_REMOTE_ENDPOINT, NULL},
    {RECEIVER_EVENT_CDC_DTR_RTS_CHANGED, handle_cdc_dtr_rts_changed},
    {RECEIVER_EVENT_SCAN_BLE, handle_scan_ble},
    {RECEIVER_EVENT_CONNECT_BLE, handle_connect_ble},
    /* 同时收到启动和端点下发事件时，先绑定 UDP 端口再下发。 */
    {RECEIVER_EVENT_START_UDP, handle_start_udp},
    {RECEIVER_EVENT_SEND_LOCAL_ENDPOINT, handle_send_local_endpoint},
};

static void receiver_event_task(void *arg)
{
    (void)arg;
    for (;;) {
        EventBits_t events = xEventGroupWaitBits(event_group, handled_events,
                                                pdTRUE, pdFALSE, portMAX_DELAY);
        for (size_t i = 0; i < sizeof(event_handlers) / sizeof(event_handlers[0]); ++i) {
            if ((events & event_handlers[i].event) != 0 && event_handlers[i].handler != NULL) {
                event_handlers[i].handler();
            }
        }
    }
}

esp_err_t receiver_events_init(void)
{
    if (event_group != NULL) {
        return ESP_OK;
    }
    for (size_t i = 0; i < sizeof(event_handlers) / sizeof(event_handlers[0]); ++i) {
        handled_events |= event_handlers[i].event;
    }
    event_group = xEventGroupCreate();
    if (event_group == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(receiver_event_task, "receiver_events", 4096, NULL, 5, NULL) != pdPASS) {
        vEventGroupDelete(event_group);
        event_group = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t receiver_events_post(EventBits_t events)
{
    if (event_group == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (events == 0 || (events & ~handled_events) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xEventGroupSetBits(event_group, events);
    return ESP_OK;
}


/* 与事件组分开：按键保存一次性结果，允许回调先于等待方到达。
 * 同键重复 push 覆盖旧值；一个键只允许一个业务等待方独占消费。
 */
static KeyWaitQueue<uint16_t, uint8_t> uint8_event_queue;

static std::chrono::milliseconds queue_duration(uint32_t milliseconds)
{
    /* 明确转换永久等待标记，避免把 UINT32_MAX 当作约 49 天的有限等待。 */
    return milliseconds == UINT32_MAX ? std::chrono::milliseconds::max()
                                    : std::chrono::milliseconds(milliseconds);
}

void receiver_events_uint8_push(uint16_t key, uint8_t value, uint32_t valid_ms)
{
    uint8_event_queue.push(key, value, queue_duration(valid_ms));
}

bool receiver_events_uint8_pop(uint16_t key, uint8_t *value, uint32_t timeout_ms)
{
    if (value == nullptr) {
        return false;
    }
    return uint8_event_queue.pop(key, *value, true, queue_duration(timeout_ms));
}
