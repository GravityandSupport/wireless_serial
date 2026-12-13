#include "system_state.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "host/ble_hs.h"
#include "esp_random.h"

static system_state_t state = {
    .ble_host_ready = false,
    .scan_running = false,
    .sender_count = 0,
    
    .ble_connected = false,
    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,

    .ssid = "",
    .pass = "",
    .use_custom_wifi_credentials = false,
    .local_port = 0,
    .remote_ip = "",
    .remote_port = 0,
};
static SemaphoreHandle_t state_mutex;

system_state_t *system_state_get(void)
{
    return &state;
}

esp_err_t system_state_init(void){
    state_mutex = xSemaphoreCreateMutex();
    if (state_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* 在启动其他任务前生成一次；ASCII '!'..'~' 共 94 个可见字符，包含数字、字母及符号。 */
    for (size_t i = 0; i < WIFI_AUTO_CREDENTIAL_LENGTH; ++i) {
        state.auto_ssid[i] = (char)('!' + esp_random() % 94);
        state.auto_pass[i] = (char)('!' + esp_random() % 94);
    }
    state.auto_ssid[WIFI_AUTO_CREDENTIAL_LENGTH] = '\0';
    state.auto_pass[WIFI_AUTO_CREDENTIAL_LENGTH] = '\0';
    return ESP_OK;
}

void system_state_lock(void)
{
    ESP_ERROR_CHECK(xSemaphoreTake(state_mutex, portMAX_DELAY) == pdTRUE
                        ? ESP_OK : ESP_FAIL);
}

void system_state_unlock(void)
{
    ESP_ERROR_CHECK(xSemaphoreGive(state_mutex) == pdTRUE ? ESP_OK : ESP_FAIL);
}

void system_state_clear_ble_handles_locked(void)
{
    state.ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    state.ble_service_start_handle = 0;
    state.ble_service_end_handle = 0;
    state.ble_mac_handle = 0;
    state.ble_device_type_handle = 0;
    state.ble_ipv4_handle = 0;
    state.ble_port_handle = 0;
    state.ble_wifi_ssid_handle = 0;
    state.ble_wifi_password_handle = 0;
    state.ble_config_handle = 0;
    state.ble_config_cccd_handle = 0;
    /* 新连接必须重新收齐端点，避免沿用上一台发送端的 IP/端口。 */
    state.remote_ip[0] = 0;
    state.remote_port = 0;
    state.ble_gatt_ready = false;
}
