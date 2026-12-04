/*
 * Adapted from Espressif ESP-IDF v5.2.1 official station example:
 * examples/wifi/getting_started/station/main/station_example_main.c
 * https://github.com/espressif/esp-idf/blob/v5.2.1/examples/wifi/getting_started/station/main/station_example_main.c
 * Original example: Public Domain (or CC0 licensed, at your option).
 * Distributed AS IS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND.
 *
 * STA 初始化及有限重连沿用官方流程。项目适配：凭据存储/访问接口、状态快照、
 * 自定义事件提交成对凭据；所有 Wi-Fi 控制操作在默认事件循环串行执行。
 */
#include "wifi_station.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

ESP_EVENT_DEFINE_BASE(RECEIVER_WIFI_EVENT);
enum { RECEIVER_WIFI_APPLY_CREDENTIALS };
static const char *TAG = "wifi_station";
static char s_ssid[RECEIVER_WIFI_SSID_MAX_LEN + 1];
static char s_password[RECEIVER_WIFI_PASSWORD_MAX_LEN + 1];
static bool s_ssid_received;
static bool s_password_received;
static bool s_ssid_updated;
static bool s_password_updated;
static bool s_initialized;
/* 以下两个变量只由默认事件循环访问。 */
static bool s_started;
static bool s_accept_events;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static receiver_wifi_status_t s_status = {
    .state = RECEIVER_WIFI_WAITING_CREDENTIALS,
};

static void clear_ip_locked(void)
{
    s_status.has_ip = false;
    s_status.ip.addr = 0;
    s_status.netmask.addr = 0;
    s_status.gateway.addr = 0;
}

static void set_failure(esp_err_t error)
{
    portENTER_CRITICAL(&s_lock);
    s_status.state = RECEIVER_WIFI_FAILED;
    s_status.connected = false;
    s_status.last_error = error;
    clear_ip_locked();
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGE(TAG, "Wi-Fi operation failed: %s", esp_err_to_name(error));
}

static esp_err_t set_credential(const char *value, bool is_ssid)
{
    if (value == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t max_len = is_ssid ? RECEIVER_WIFI_SSID_MAX_LEN : RECEIVER_WIFI_PASSWORD_MAX_LEN;
    size_t len = strnlen(value, max_len + 1);
    if (len > max_len || (is_ssid && len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_ssid) {
        if (len != 0 && len < 8) {
            return ESP_ERR_INVALID_ARG;
        }
        if (len == 64 && strspn(value, "0123456789abcdefABCDEF") != 64) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    portENTER_CRITICAL(&s_lock);
    if (is_ssid) {
        memset(s_ssid, 0, sizeof(s_ssid));
        memcpy(s_ssid, value, len);
        s_ssid_received = true;
        s_ssid_updated = true;
    } else {
        memset(s_password, 0, sizeof(s_password));
        memcpy(s_password, value, len);
        s_password_received = true;
        s_password_updated = true;
    }
    bool ready = s_initialized && s_ssid_updated && s_password_updated;
    portEXIT_CRITICAL(&s_lock);
    /* 非阻塞投递，避免 BLE 主机任务等待 Wi-Fi 操作。队列满时允许调用者重试。 */
    return ready ? esp_event_post(RECEIVER_WIFI_EVENT, RECEIVER_WIFI_APPLY_CREDENTIALS,
                                  NULL, 0, 0) : ESP_OK;
}

esp_err_t receiver_wifi_set_ssid(const char *ssid)
{
    return set_credential(ssid, true);
}

esp_err_t receiver_wifi_set_password(const char *password)
{
    return set_credential(password, false);
}

static esp_err_t get_credential(char *buffer, size_t size, bool is_ssid)
{
    if (buffer == NULL || size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_lock);
    bool received = is_ssid ? s_ssid_received : s_password_received;
    const char *value = is_ssid ? s_ssid : s_password;
    size_t required = strlen(value) + 1;
    esp_err_t result = !received ? ESP_ERR_INVALID_STATE :
                       size < required ? ESP_ERR_INVALID_SIZE : ESP_OK;
    if (result == ESP_OK) {
        memcpy(buffer, value, required);
    }
    portEXIT_CRITICAL(&s_lock);
    return result;
}

esp_err_t receiver_wifi_get_ssid(char *buffer, size_t size)
{
    return get_credential(buffer, size, true);
}

esp_err_t receiver_wifi_get_password(char *buffer, size_t size)
{
    return get_credential(buffer, size, false);
}

esp_err_t receiver_wifi_get_status(receiver_wifi_status_t *status)
{
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_lock);
    *status = s_status;
    status->ssid_received = s_ssid_received;
    status->password_received = s_password_received;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

static void apply_credentials(void)
{
    wifi_config_t config = {0};
    portENTER_CRITICAL(&s_lock);
    if (!s_ssid_received || !s_password_received || !s_ssid_updated || !s_password_updated) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    memcpy(config.sta.ssid, s_ssid, strlen(s_ssid));
    memcpy(config.sta.password, s_password, strlen(s_password));
    config.sta.threshold.authmode = s_password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    s_ssid_updated = false;
    s_password_updated = false;
    s_status.state = RECEIVER_WIFI_CONNECTING;
    s_status.connected = false;
    s_status.retry_count = 0;
    s_status.disconnect_reason = 0;
    s_status.last_error = ESP_OK;
    clear_ip_locked();
    portEXIT_CRITICAL(&s_lock);

    /* stop/start 切换凭据；旧连接事件排在新的 STA_START 前，期间不触发重连。 */
    s_accept_events = false;
    esp_err_t err = ESP_OK;
    if (s_started) {
        err = esp_wifi_stop();
        if (err == ESP_OK) {
            s_started = false;
        }
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &config);
    }
    memset(config.sta.password, 0, sizeof(config.sta.password));
    if (err == ESP_OK) {
        err = esp_wifi_start();
        s_started = err == ESP_OK;
    }
    if (err != ESP_OK) {
        set_failure(err);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == RECEIVER_WIFI_EVENT) {
        apply_credentials();
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        s_accept_events = true;
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            set_failure(err);
        }
        return;
    }
    if (!s_accept_events) {
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        portENTER_CRITICAL(&s_lock);
        s_status.connected = true;
        s_status.state = RECEIVER_WIFI_CONNECTED;
        portEXIT_CRITICAL(&s_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        portENTER_CRITICAL(&s_lock);
        s_status.connected = false;
        clear_ip_locked();
        s_status.disconnect_reason = event->reason;
        s_status.state = RECEIVER_WIFI_DISCONNECTED;
        bool retry = s_status.retry_count < CONFIG_RECEIVE_WIFI_MAXIMUM_RETRY;
        if (retry) {
            ++s_status.retry_count;
            s_status.state = RECEIVER_WIFI_CONNECTING;
        } else {
            s_status.state = RECEIVER_WIFI_FAILED;
            s_status.last_error = ESP_FAIL;
        }
        int count = s_status.retry_count;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGW(TAG, "Disconnected, reason=%u; retry=%d/%d", (unsigned)event->reason,
                 count, CONFIG_RECEIVE_WIFI_MAXIMUM_RETRY);
        if (retry) {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                set_failure(err);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        portENTER_CRITICAL(&s_lock);
        s_status.connected = true;
        s_status.has_ip = true;
        s_status.ip = event->ip_info.ip;
        s_status.netmask = event->ip_info.netmask;
        s_status.gateway = event->ip_info.gw;
        s_status.state = RECEIVER_WIFI_GOT_IP;
        s_status.retry_count = 0;
        s_status.last_error = ESP_OK;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        portENTER_CRITICAL(&s_lock);
        clear_ip_locked();
        if (s_status.connected) {
            s_status.state = RECEIVER_WIFI_CONNECTED;
        }
        portEXIT_CRITICAL(&s_lock);
    }
}

void receiver_wifi_start(void)
{
    portENTER_CRITICAL(&s_lock);
    bool initialized = s_initialized;
    portEXIT_CRITICAL(&s_lock);
    if (initialized) {
        return;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    /* 运行期凭据只保存 RAM，不写入 Wi-Fi 驱动的 NVS 配置。 */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(RECEIVER_WIFI_EVENT, RECEIVER_WIFI_APPLY_CREDENTIALS,
                                              wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    portENTER_CRITICAL(&s_lock);
    s_initialized = true;
    bool ready = s_ssid_received && s_password_received;
    portEXIT_CRITICAL(&s_lock);
    if (ready) {
        ESP_ERROR_CHECK(esp_event_post(RECEIVER_WIFI_EVENT, RECEIVER_WIFI_APPLY_CREDENTIALS,
                                      NULL, 0, portMAX_DELAY));
    }
    ESP_LOGI(TAG, "Wi-Fi initialized; waiting for both SSID and password");
}
