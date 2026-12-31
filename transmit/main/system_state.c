#include "system_state.h"
#include "host/ble_hs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "../../common/ble_config.h"

static system_state_t state = {
    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,
    .baud_rate = CONFIG_TRANSMIT_UART_BAUD_RATE,
    .data_bits = 8,
    .stop_bits = BLE_CONFIG_STOP_BITS_1,
    .parity = BLE_CONFIG_PARITY_NONE,
    .local_ip = "0.0.0.0",
    .remote_ip = "0.0.0.0",
    .relay_mode = RELAY_MODE_TCP,
};
static StaticSemaphore_t state_mutex_buffer;
static SemaphoreHandle_t state_mutex;

esp_err_t system_state_init(void)
{
    if (state_mutex == NULL) {
        state_mutex = xSemaphoreCreateMutexStatic(&state_mutex_buffer);
        if (state_mutex == NULL) return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

system_state_t *system_state_get(void)
{
    return &state;
}

void system_state_lock(void)
{
    ESP_ERROR_CHECK(xSemaphoreTake(state_mutex, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL);
}

void system_state_unlock(void)
{
    ESP_ERROR_CHECK(xSemaphoreGive(state_mutex) == pdTRUE ? ESP_OK : ESP_FAIL);
}
