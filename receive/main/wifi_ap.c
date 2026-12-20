/* Adapted from Espressif's Public Domain / CC0 softap_sta example:
 * examples/wifi/softap_sta/main/softap_sta.c
 * This module uses the AP portion only; no STA uplink or NAPT is started.
 */
#include "wifi_ap.h"
#include <string.h>
#include <sys/lock.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "receiver_events.h"

static const char *TAG = "receiver_ap";
static _lock_t api_lock;
static esp_netif_t *ap_netif;
static esp_event_handler_instance_t wifi_handler;
static bool initialized;
static bool started;

void receiver_wifi_ap_generate_credentials(char *ssid, char *password)
{
    if (ssid == NULL || password == NULL) {
        return;
    }
    /* 不保存全局凭据；沿用 ASCII '!'..'~' 的 94 个可见字符及 8 字节长度。 */
    for (size_t i = 0; i < WIFI_AUTO_CREDENTIAL_LENGTH; ++i) {
        ssid[i] = (char)('!' + esp_random() % 94);
        password[i] = (char)('!' + esp_random() % 94);
    }
    ssid[WIFI_AUTO_CREDENTIAL_LENGTH] = '\0';
    password[WIFI_AUTO_CREDENTIAL_LENGTH] = '\0';
}

bool wifi_credentials_valid(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL) {
        return false;
    }
    /* 沿用原校验规则，最多读取上限加一个字节，同时确认存在结尾 NUL。 */
    size_t ssid_len = strnlen(ssid, WIFI_CREDENTIAL_SSID_MAX + 1);
    size_t pass_len = strnlen(password, WIFI_CREDENTIAL_PASSWORD_MAX + 1);
    return ssid_len > 0 && ssid_len <= WIFI_CREDENTIAL_SSID_MAX &&
           (pass_len == 0 || (pass_len >= 8 && pass_len <= 63) ||
            (pass_len == 64 && strspn(password, "0123456789abcdefABCDEF") == 64));
}

static void ap_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *event = data;
        ESP_LOGI(TAG, "Station " MACSTR " joined, AID=%d", MAC2STR(event->mac), event->aid);

        esp_err_t rc = receiver_events_post(RECEIVER_EVENT_SEND_LOCAL_ENDPOINT);
        if (rc != ESP_OK) {
            ESP_LOGE(TAG, "Failed to post local endpoint event; rc=%d", rc);
        }
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *event = data;
        ESP_LOGI(TAG, "Station " MACSTR " left, AID=%d", MAC2STR(event->mac), event->aid);
    }
}

static esp_err_t init_ap(void)
{
    if (initialized) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    ap_netif = esp_netif_create_default_wifi_ap();
    if (ap_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&config);
    if (err != ESP_OK) {
        esp_netif_destroy_default_wifi(ap_netif);
        ap_netif = NULL;
        return err;
    }
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                             ap_event, NULL, &wifi_handler);
    if (err != ESP_OK) {
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(ap_netif);
        ap_netif = NULL;
        return err;
    }
    initialized = true;
    return ESP_OK;
}

esp_err_t receiver_wifi_ap_start(const char *ssid, const char *passwd)
{
    if (!wifi_credentials_valid(ssid, passwd)) {
        return ESP_ERR_INVALID_ARG;
    }
    _lock_acquire(&api_lock);
    if (started) {
        _lock_release(&api_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = init_ap();
    wifi_config_t config = {0};
    size_t ssid_len = strlen(ssid);
    memcpy(config.ap.ssid, ssid, ssid_len);
    config.ap.ssid_len = ssid_len;
    memcpy(config.ap.password, passwd, strlen(passwd));
    config.ap.channel = 1;
    config.ap.max_connection = 4;
    config.ap.authmode = passwd[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.ap.pmf_cfg.required = false;
    if (err == ESP_OK) {
        err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_AP);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &config);
    }
    memset(config.ap.password, 0, sizeof(config.ap.password));
    if (err == ESP_OK) {
        err = esp_wifi_start();
        started = err == ESP_OK;
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "AP started; SSID=%s channel=1 max_stations=4", ssid);
    } else {
        ESP_LOGE(TAG, "AP start failed: %s", esp_err_to_name(err));
    }
    _lock_release(&api_lock);
    return err;
}

esp_err_t receiver_wifi_ap_stop(void)
{
    _lock_acquire(&api_lock);
    esp_err_t err = started ? esp_wifi_stop() : ESP_OK;
    if (err == ESP_OK) {
        started = false;
    }
    _lock_release(&api_lock);
    return err;
}
