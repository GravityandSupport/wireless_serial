#include "system_state.h"
#include "receiver_def.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "host/ble_hs.h"

static system_state_t state = {
    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,

    .ssid = "",
    .pass = "",
    .use_custom_wifi_credentials = false,
    .local_port = 0,
    .remote_ip = "",
    .remote_port = 0,
    /* 与发送端默认 UART 参数一致；后续修改须持状态锁，再按需调用发送函数。 */
    .baud_rate = 115200,
    .data_bits = 8,
    .stop_bits = BLE_CONFIG_STOP_BITS_1,
    .parity = BLE_CONFIG_PARITY_NONE,
};
/* FreeRTOS 静态互斥量：控制块由本模块保存，初始化不申请互斥量堆内存。
 * 同一把锁保护 RAM 状态及 NVS 读/set+commit，保证字段读写不会相互交错；
 * 因此持久化期间访问状态的其他任务会等待 Flash 操作完成。
 */
static StaticSemaphore_t state_mutex_buffer;
static SemaphoreHandle_t state_mutex;
static nvs_handle_t state_nvs_handle;

system_state_t *system_state_get(void)
{
    return &state;
}

esp_err_t system_state_init(void)
{
    /* 初始化仅由 app_main 在启动消费者前调用；重复调用不重新分配资源。 */
    if (state_nvs_handle != 0) {
        return ESP_OK;
    }
    if (state_mutex == NULL) {
        state_mutex = xSemaphoreCreateMutexStatic(&state_mutex_buffer);
        if (state_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* app_main 已初始化 NVS 分区；这里仅打开命名空间，不擦除已有配置。 */
    nvs_handle_t handle;
    esp_err_t result = nvs_open("system_state", NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        /* 静态互斥量保留供下次初始化重试，不重复创建或发布失败的句柄。 */
        return result;
    }
    state_nvs_handle = handle;
    return ESP_OK;
}

nvs_handle_t system_state_nvs_get_handle(void)
{
    return state_nvs_handle;
}

static esp_err_t validate_nvs_field(const char *key, size_t offset, size_t size)
{
    if (key == NULL || key[0] == 0 ||
        strnlen(key, NVS_KEY_NAME_MAX_SIZE) >= NVS_KEY_NAME_MAX_SIZE ||
        size == 0 || offset >= sizeof(state) || size > sizeof(state) - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    return state_nvs_handle != 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t system_state_nvs_write_field(const char *key, size_t offset, size_t size)
{
    esp_err_t result = validate_nvs_field(key, offset, size);
    if (result != ESP_OK) {
        return result;
    }
    system_state_lock();
    /* 从取字段到提交始终持有状态锁，直接保存该字段的稳定内容。 */
    result = nvs_set_blob(state_nvs_handle, key, (const uint8_t *)&state + offset, size);
    if (result == ESP_OK) {
        result = nvs_commit(state_nvs_handle);
    }
    system_state_unlock();
    return result;
}

esp_err_t system_state_nvs_read_field(const char *key, size_t offset, size_t size)
{
    esp_err_t result = validate_nvs_field(key, offset, size);
    if (result != ESP_OK) {
        return result;
    }
    uint8_t value[sizeof(system_state_t)];
    system_state_lock();
    size_t stored_size = 0;
    result = nvs_get_blob(state_nvs_handle, key, NULL, &stored_size);
    if (result == ESP_OK && stored_size != size) {
        result = ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (result == ESP_OK) {
        result = nvs_get_blob(state_nvs_handle, key, value, &stored_size);
        /* 再次检查实际长度，禁止把旧版本的短值或异常数据覆盖到状态中。 */
        if (result == ESP_OK && stored_size != size) {
            result = ESP_ERR_NVS_INVALID_LENGTH;
        }
    }
    if (result == ESP_OK) {
        memcpy((uint8_t *)&state + offset, value, size);
    }
    system_state_unlock();
    return result;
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
