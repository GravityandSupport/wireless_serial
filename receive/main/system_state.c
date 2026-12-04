#include "system_state.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "host/ble_hs.h"

static system_state_t state = {
    .ble_host_ready = false,
    .scan_running = false,
    .sender_count = 0,
    
    .ble_connected = false,
    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,

    .ssid = "test_wifi_ssid",
    .pass = "12345678",
    .local_port = 1234,
};
static SemaphoreHandle_t state_mutex;

system_state_t *system_state_get(void)
{
    return &state;
}

esp_err_t system_state_init(void){
    state_mutex = xSemaphoreCreateMutex();
    return state_mutex ? ESP_OK : ESP_ERR_NO_MEM;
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
    state.ble_gatt_ready = false;
}
