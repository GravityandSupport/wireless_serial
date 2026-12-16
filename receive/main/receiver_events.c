#include "receiver_events.h"
#include <string.h>
#include <stdio.h>
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "host/ble_hs.h"
#include "receiver_connect.h"
#include "receiver_scan.h"
#include "receiver_send.h"
#include "data_relay.h"
#include "receiver_usb.h"
#include "system_state.h"
#include "wifi_ap.h"
#include "wifi_credentials.h"
#include "esp_random.h"
#include "esp_wifi.h"

#define BLE_WRITE_WAIT_MS 1000

static const char *TAG = "receiver_events";
static EventGroupHandle_t event_group;
static EventBits_t handled_events;

/* 超时不取消 GATT 请求，静态上下文须保留至迟到回调完成。
 * 仅事件任务使用；上次完成前不允许复用，避免不同消息互相覆盖。
 */
static receiver_ble_send_context_t send_context;

static bool send_ble_value(const char *name, uint16_t handle, const char *value)
{
    int rc = receiver_ble_send(handle, value, (uint16_t)strlen(value), &send_context);
    if (rc != 0) {
        ESP_LOGW(TAG, "%s write request failed; rc=%d", name, rc);
        return false;
    }

    rc = receiver_ble_send_wait(&send_context, BLE_WRITE_WAIT_MS);
    if (rc == BLE_HS_ETIMEOUT) {
        ESP_LOGW(TAG, "%s write wait timed out after %d ms", name, BLE_WRITE_WAIT_MS);
        return false;
    }

    if (rc != 0) {
        ESP_LOGW(TAG, "%s write wait failed; rc=%d", name, rc);
        return false;
    }
    
    if (send_context.status != 0) {
        ESP_LOGW(TAG, "%s write failed; status=%d", name, send_context.status);
        return false;
    }
    ESP_LOGI(TAG, "%s write succeeded", name);
    return true;
}

static void send_wifi_credentials(const char *ssid, const char *pass)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    bool ready = state->ble_host_ready && state->ble_connected && state->ble_gatt_ready;
    uint16_t ssid_handle = state->ble_wifi_ssid_handle;
    uint16_t pass_handle = state->ble_wifi_password_handle;
    system_state_unlock();
    if (!ready) {
        ESP_LOGW(TAG, "Wi-Fi configuration skipped; BLE is no longer ready");
        return;
    }

    if (send_ble_value("SSID", ssid_handle, ssid)) {
        send_ble_value("Password", pass_handle, pass);
    }
}

static void handle_send_wifi_credentials(void)
{
    wifi_config_t config = {0};
    esp_err_t rc = esp_wifi_get_config(WIFI_IF_AP, &config);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read current AP configuration; rc=%s", esp_err_to_name(rc));
        memset(&config, 0, sizeof(config));
        return;
    }
    /* 驱动中的 SSID 最多 32 字节，满长度时不保证含 NUL；本地缓冲额外预留终止符。 */
    size_t ssid_length = config.ap.ssid_len;
    if (ssid_length == 0) {
        ssid_length = strnlen((const char *)config.ap.ssid, sizeof(config.ap.ssid));
    }
    if (ssid_length > WIFI_SSID_MAX) {
        ESP_LOGW(TAG, "Invalid current AP SSID length: %u", (unsigned)ssid_length);
        memset(&config, 0, sizeof(config));
        return;
    }
    char ssid[WIFI_SSID_MAX + 1] = {0};
    char pass[WIFI_PASSWORD_MAX + 1] = {0};
    memcpy(ssid, config.ap.ssid, ssid_length);
    memcpy(pass, config.ap.password, sizeof(config.ap.password));
    memset(&config, 0, sizeof(config));
    if (wifi_credentials_valid(ssid, pass)) {
        /* 使用驱动当前配置，不覆盖系统状态中的待应用自定义配置。 */
        send_wifi_credentials(ssid, pass);
    } else {
        ESP_LOGW(TAG, "Current AP credentials are invalid; skipping BLE write");
    }
    memset(pass, 0, sizeof(pass));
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

static void handle_start_ap(void)
{
    char ssid[WIFI_SSID_MAX + 1];
    char pass[WIFI_PASSWORD_MAX + 1];
    system_state_lock();
    const system_state_t *state = system_state_get();
    if (state->use_custom_wifi_credentials) {
        memcpy(ssid, state->ssid, sizeof(ssid));
        memcpy(pass, state->pass, sizeof(pass));
    } else {
        memcpy(ssid, state->auto_ssid, sizeof(state->auto_ssid));
        memcpy(pass, state->auto_pass, sizeof(state->auto_pass));
    }
    system_state_unlock();
    /* 无效自定义配置不停止已有 AP；Wi-Fi 启停及 BLE 等待都不能持系统状态锁。 */
    if (!wifi_credentials_valid(ssid, pass)) {
        ESP_LOGW(TAG, "AP start skipped; invalid custom SSID/password");
        memset(pass, 0, sizeof(pass));
        return;
    }
    esp_err_t rc = receiver_wifi_ap_stop(); /* 幂等接口，未启动时无操作。 */
    if (rc == ESP_OK) {
        rc = receiver_wifi_ap_start(ssid, pass);
    }
    if (rc == ESP_OK) {
        /* 由独立事件读取驱动实际配置并下发，避免发送尚未应用的系统状态值。 */
        rc = receiver_events_post(RECEIVER_EVENT_SEND_WIFI_CREDENTIALS);
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "Failed to post Wi-Fi credentials event; rc=%s", esp_err_to_name(rc));
        }
    } else {
        ESP_LOGW(TAG, "AP restart failed; rc=%s", esp_err_to_name(rc));
    }
    memset(pass, 0, sizeof(pass));
}

static void handle_ble_ready(void)
{
    esp_err_t rc = receiver_events_post(RECEIVER_EVENT_START_AP);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "Failed to post AP start event; rc=%s", esp_err_to_name(rc));
    }
}

static void handle_send_local_endpoint(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    bool ready = state->ble_host_ready && state->ble_connected && state->ble_gatt_ready;
    uint16_t ipv4_handle = state->ble_ipv4_handle;
    uint16_t port_handle = state->ble_port_handle;
    system_state_unlock();
    if (!ready || ipv4_handle == 0 || port_handle == 0) {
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
    if (rc != 0) {
        ESP_LOGW(TAG, "BLE connection request failed; rc=%d", rc);
        uint8_t status = RECEIVER_HID_CONNECT_FAILED; /* 连接请求失败，使用连接状态宏。 */
        esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                 RECEIVER_HID_SUB_BLE_CONNECT_RESULT, &status, 1);
        if (send_rc != ESP_OK) {
            ESP_LOGW(TAG, "BLE connection failure reply failed; rc=%s", esp_err_to_name(send_rc));
        }
    }
}

static void handle_scan_ble(void)
{
    int rc = ble_scan_once(3500);
    if (rc != 0) {
        uint8_t status = RECEIVER_HID_SCAN_FAILED;
        esp_err_t send_rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                                 RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
        ESP_LOGW(TAG, "Scan request failed; rc=%d HID reply=%s", rc, esp_err_to_name(send_rc));
    }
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
    {RECEIVER_EVENT_START_AP, handle_start_ap},
    {RECEIVER_EVENT_SEND_WIFI_CREDENTIALS, handle_send_wifi_credentials},
    {RECEIVER_EVENT_CDC_DTR_RTS_CHANGED, handle_cdc_dtr_rts_changed},
    {RECEIVER_EVENT_SCAN_BLE, handle_scan_ble},
    {RECEIVER_EVENT_CONNECT_BLE, handle_connect_ble},
    /* 同时收到启动和端点下发事件时，先绑定 UDP 端口再下发。 */
    {RECEIVER_EVENT_START_UDP, handle_start_udp},
    {RECEIVER_EVENT_BLE_READY, handle_ble_ready},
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
