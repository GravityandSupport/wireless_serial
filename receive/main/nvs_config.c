#include "nvs_config.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "receiver_def.h"
#include "system_state.h"

/* 短键最多 14 字节，长键固定 10 字节，缓冲区还需包含结尾 NUL。 */
enum { CONFIG_DIRECT_KEY_LIMIT = 15, CONFIG_SHORT_KEY_LENGTH = 10 };
_Static_assert(NVS_KEY_NAME_MAX_SIZE >= CONFIG_DIRECT_KEY_LIMIT, "NVS 键缓冲区无法容纳配置键");

static uint64_t fnv1a_64(const char *text)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    while (*text != '\0') {
        /* 按无符号字节参与哈希，uint64_t 乘法自然按 64 位回绕。 */
        hash ^= (unsigned char)*text++;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static void make_nvs_key(const char *member_name, char key[NVS_KEY_NAME_MAX_SIZE])
{
    size_t length = strlen(member_name);
    if (length < CONFIG_DIRECT_KEY_LIMIT) {
        memcpy(key, member_name, length + 1);
        return;
    }
    static const char charset[] =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    uint64_t hash = fnv1a_64(member_name);
    /* 与主机示例一致，仅保留 10 位 Base62，最高位不足时补字符 0。
     * 此压缩映射不保证无碰撞；字段重命名也会改变对应的持久化键。 */
    for (size_t i = CONFIG_SHORT_KEY_LENGTH; i > 0; --i) {
        key[i - 1] = charset[hash % 62];
        hash /= 62;
    }
    key[CONFIG_SHORT_KEY_LENGTH] = '\0';
}

static const nvs_config_t defaults = {
    .baud_rate = 115200,
    .data_bits = 8,
    .stop_bits = BLE_CONFIG_STOP_BITS_1,
    .parity = BLE_CONFIG_PARITY_NONE,
    .relay_mode = RELAY_MODE_TCP,
};
static nvs_config_t config;
static StaticSemaphore_t config_mutex_buffer;
static SemaphoreHandle_t config_mutex;
static nvs_handle_t config_handle;
static bool initialized;

esp_err_t nvs_config_init(void)
{
    /* 初始化由启动线程串行调用，消费者启动后只使用读写接口。 */
    if (initialized) {
        return ESP_OK;
    }
    if (config_mutex == NULL) {
        config_mutex = xSemaphoreCreateMutexStatic(&config_mutex_buffer);
        if (config_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    nvs_handle_t handle;
    esp_err_t result = nvs_open("system_state", NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        return result;
    }
    /* 先提供给 NVS 直读接口使用；快照及写入接口仍由 initialized 阻止提前访问。 */
    config_handle = handle;

    /* 每次重试从默认值开始，缺键不继承上次失败留下的部分缓存。 */
    config = defaults;
#define LOAD_CONFIG_FIELD(member) \
    do { \
        result = NVS_CONFIG_READ_NVS(member, &config.member, sizeof(config.member)); \
        if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) { \
            goto load_failed; \
        } \
    } while (0)
    LOAD_CONFIG_FIELD(ssid);
    LOAD_CONFIG_FIELD(pass);
    LOAD_CONFIG_FIELD(use_custom_wifi_credentials);
    LOAD_CONFIG_FIELD(baud_rate);
    LOAD_CONFIG_FIELD(data_bits);
    LOAD_CONFIG_FIELD(stop_bits);
    LOAD_CONFIG_FIELD(parity);
    LOAD_CONFIG_FIELD(relay_mode);
    LOAD_CONFIG_FIELD(ble_mac);
#undef LOAD_CONFIG_FIELD

    initialized = true;
    return ESP_OK;

load_failed:
    nvs_close(config_handle);
    config_handle = 0;
    return result;
}

static esp_err_t validate_field(const char *member_name, size_t offset,
                                size_t field_size, const void *data, size_t length)
{
    if (member_name == NULL || member_name[0] == '\0' || data == NULL ||
        field_size == 0 || offset >= sizeof(config) ||
        field_size > sizeof(config) - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    if (length != field_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

esp_err_t nvs_config_read_nvs_field(const char *member_name, size_t offset, size_t field_size,
                                    void *data, size_t length)
{
    esp_err_t result = validate_field(member_name, offset, field_size, data, length);
    if (result != ESP_OK) {
        return result;
    }
    if (config_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    char key[NVS_KEY_NAME_MAX_SIZE];
    make_nvs_key(member_name, key);
    uint8_t value[sizeof(nvs_config_t)];
    size_t stored_length = 0;
    ESP_ERROR_CHECK(xSemaphoreTake(config_mutex, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL);
    result = nvs_get_blob(config_handle, key, NULL, &stored_length);
    if (result == ESP_OK && stored_length != field_size) {
        result = ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (result == ESP_OK) {
        /* 临时缓冲承接读取；包括二次长度检查在内全部成功后，才修改调用方数据。 */
        result = nvs_get_blob(config_handle, key, value, &stored_length);
        if (result == ESP_OK && stored_length != field_size) {
            result = ESP_ERR_NVS_INVALID_LENGTH;
        }
    }
    if (result == ESP_OK) {
        memcpy(data, value, length);
    }
    ESP_ERROR_CHECK(xSemaphoreGive(config_mutex) == pdTRUE ? ESP_OK : ESP_FAIL);
    return result;
}

esp_err_t nvs_config_read_field(const char *member_name, size_t offset, size_t field_size,
                                void *data, size_t length)
{
    esp_err_t result = validate_field(member_name, offset, field_size, data, length);
    if (result != ESP_OK) {
        return result;
    }
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_ERROR_CHECK(xSemaphoreTake(config_mutex, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL);
    memcpy(data, (const uint8_t *)&config + offset, length);
    ESP_ERROR_CHECK(xSemaphoreGive(config_mutex) == pdTRUE ? ESP_OK : ESP_FAIL);
    return ESP_OK;
}

esp_err_t nvs_config_write_field(const char *member_name, size_t offset, size_t field_size,
                                 const void *data, size_t length)
{
    esp_err_t result = validate_field(member_name, offset, field_size, data, length);
    if (result != ESP_OK) {
        return result;
    }
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_ERROR_CHECK(xSemaphoreTake(config_mutex, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL);
    /* 快照保证持久化内容与成功后发布的缓存一致，调用方仍须保护输入缓冲。 */
    uint8_t value[sizeof(nvs_config_t)];
    memcpy(value, data, length);
    char key[NVS_KEY_NAME_MAX_SIZE];
    make_nvs_key(member_name, key);
    result = nvs_set_blob(config_handle, key, value, length);
    if (result == ESP_OK) {
        result = nvs_commit(config_handle);
    }
    if (result == ESP_OK) {
        memcpy((uint8_t *)&config + offset, value, length);
    }
    ESP_ERROR_CHECK(xSemaphoreGive(config_mutex) == pdTRUE ? ESP_OK : ESP_FAIL);
    return result;
}
