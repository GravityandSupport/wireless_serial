/*
 * Adapted from Espressif ESP-IDF v5.2.1 official station example:
 * examples/wifi/getting_started/station/main/station_example_main.c
 * https://github.com/espressif/esp-idf/blob/v5.2.1/examples/wifi/getting_started/station/main/station_example_main.c
 * Original example: Public Domain (or CC0 licensed, at your option).
 * Distributed AS IS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 *
 * STA 初始化时启动驱动但不连接；事件线程快照凭据后显式发起连接。
 * 只有取得 IP 后才发布连接就绪，状态读写持锁，持锁时不调用 Wi-Fi API。
 */
#include "wifi_station.h"
#include "data_relay.h"
#include "system_state.h"
#include <string.h>
#include <stdio.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

static const char *TAG = "wifi_station";
static bool s_initialized;

/* 调用者持系统状态锁；IP 只由 Wi-Fi 模块维护，UDP 线程仅维护监听端口。 */
static void clear_connection(void)
{
    system_state_t *state = system_state_get();
    state->wifi_connected = false;
    strcpy(state->local_ip, "0.0.0.0");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    system_state_lock();
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        clear_connection();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // 关联成功尚不代表网络可用，必须等到 GOT_IP 才发布连接就绪。
        clear_connection();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        clear_connection();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        system_state_t *state = system_state_get();
        state->wifi_connected = true;
        snprintf(state->local_ip, sizeof(state->local_ip), IPSTR, IP2STR(&event->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        clear_connection();
    }
    system_state_unlock();
    // 日志放在状态锁外；只在异步状态节点打印，不在数据转发循环刷屏。
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        ESP_LOGW(TAG, "[状态] Wi-Fi STA 已停止，网络就绪状态已清除");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "[状态] Wi-Fi 已关联 AP，等待 DHCP 获取 IP");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = (const wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "[状态] Wi-Fi 已断开，reason=%u，网络就绪状态已清除", event != NULL ? event->reason : 0);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "[状态] Wi-Fi 网络就绪，IP=" IPSTR "，等待端点上报事件", IP2STR(&event->ip_info.ip));
        // 接收端在 AP_STACONNECTED 时就写端口，此时本端 DHCP 可能未完成；
        // 取得 IP 后再投递端点上报事件，补发 IP/端口并在确认后触发 UDP 重建。
        if (!data_relay_event_push(TRANSMIT_EVENT_SEND_ENDPOINT)) {
            ESP_LOGW(TAG, "Endpoint send event queue full");
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "[状态] Wi-Fi 已丢失 IP，网络就绪状态已清除");
    }
}

esp_err_t transmit_wifi_init(void)
{
    // app_main 在事件线程和 BLE 生产者之前串行初始化，重复调用不重建驱动。
    if (s_initialized) return ESP_OK;
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    ESP_ERROR_CHECK(err == ESP_ERR_INVALID_STATE ? ESP_OK : err);
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_sta() != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_initialized = true;
    ESP_LOGI(TAG, "[状态] Wi-Fi STA 驱动已启动，等待 BLE 下发凭据");
    return ESP_OK;
}

esp_err_t transmit_wifi_start(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL) return ESP_ERR_INVALID_ARG;
    const size_t ssid_len = strnlen(ssid, TRANSMIT_WIFI_SSID_MAX_LEN + 1);
    const size_t pass_len = strnlen(password, TRANSMIT_WIFI_PASSWORD_MAX_LEN + 1);
    if (ssid_len == 0 || ssid_len > TRANSMIT_WIFI_SSID_MAX_LEN ||
        pass_len > TRANSMIT_WIFI_PASSWORD_MAX_LEN || (pass_len != 0 && pass_len < 8) ||
        (pass_len == 64 && strspn(password, "0123456789abcdefABCDEF") != 64)) {
        return ESP_ERR_INVALID_ARG;
    }
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, ssid_len);
    memcpy(config.sta.password, password, pass_len);
    config.sta.threshold.authmode = pass_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    if (!s_initialized) {
        memset(config.sta.password, 0, sizeof(config.sta.password));
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        // 旧连接已断开，立即撤销就绪状态，不依赖异步断开回调的到达时机。
        system_state_lock();
        clear_connection();
        system_state_unlock();
        err = esp_wifi_set_config(WIFI_IF_STA, &config);
    }
    memset(config.sta.password, 0, sizeof(config.sta.password));
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "STA connection request failed: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "[状态] Wi-Fi 连接请求已提交，等待关联及获取 IP");
    return err;
}
