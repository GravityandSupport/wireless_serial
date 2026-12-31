#include "system_state.h"
#include "receiver_def.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "host/ble_hs.h"
#include "nvs.h"

static system_state_t state = {
    /* 设备角色由角色 GPIO 在 role_detect_init 中写入；开机先按接收端占位。 */
    .device_role = DEVICE_ROLE_RECEIVER,

    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,

    .ssid = "",
    .pass = "",
    .use_custom_wifi_credentials = false,
    .local_port = 0,
    .remote_ip = "",
    .remote_port = 0,
    .relay_mode = RELAY_MODE_TCP,
    .wifi_connected = false,
    .local_ip = "0.0.0.0",
    /* 双角色共用默认 UART 参数；后续修改须持状态锁，再按需调用发送函数。 */
    .baud_rate = 115200,
    .data_bits = 8,
    .stop_bits = BLE_CONFIG_STOP_BITS_1,
    .parity = BLE_CONFIG_PARITY_NONE,
};
/* 静态互斥量只保护运行状态，持久化配置由独立模块管理。 */
static StaticSemaphore_t state_mutex_buffer;
static SemaphoreHandle_t state_mutex;

system_state_t *system_state_get(void)
{
    return &state;
}

uint8_t system_state_role(void)
{
    /* 角色由 role_detect_init 在任何消费者启动前写入一次，运行期间只读，
     * 免锁读取；高频 USB 回调路径调用本函数避免互斥量开销。 */
    return state.device_role;
}

esp_err_t system_state_init(void)
{
    /* 初始化仅由 app_main 在启动消费者前调用；重复调用不重新分配资源。 */
    if (state_mutex == NULL) {
        state_mutex = xSemaphoreCreateMutexStatic(&state_mutex_buffer);
        if (state_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* NVS 句柄已由更早的 nvs_config_init 打开；从持久化配置加载中继模式。
     * 缺键保留静态默认 RELAY_MODE_TCP；持久化值非法时回落 TCP，
     * 避免未知值导致 UDP/TCP 两条链路都不启动。 */
    const esp_err_t result = NVS_CONFIG_READ_NVS(relay_mode, &state.relay_mode, sizeof(state.relay_mode));
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
        return result;
    }
    if (state.relay_mode != RELAY_MODE_TCP && state.relay_mode != RELAY_MODE_UDP) {
        state.relay_mode = RELAY_MODE_TCP;
    }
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
}
