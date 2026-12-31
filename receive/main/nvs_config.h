#ifndef RECEIVER_NVS_CONFIG_H
#define RECEIVER_NVS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "nimble/ble.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_SSID_MAX 32
#define WIFI_PASSWORD_MAX 64

/* 仅保存可持久化配置；连接句柄、队列及当前网络端点不属于配置。
 * 实际缓存为模块私有对象，调用方通过字段接口复制，不能直接修改。 */
typedef struct {
    char ssid[WIFI_SSID_MAX + 1];
    char pass[WIFI_PASSWORD_MAX + 1];
    bool use_custom_wifi_credentials;
    uint32_t baud_rate;
    uint8_t data_bits;
    uint8_t stop_bits;
    uint8_t parity;

    /* 中继链路模式：RELAY_MODE_TCP / RELAY_MODE_UDP（宏在 system_state.h），缺省 TCP。 */
    uint8_t relay_mode;

    ble_addr_t ble_mac; // 上次连接的蓝牙地址
} nvs_config_t;

/* nvs_flash_init 成功后、启动消费者前调用；成功后重复调用不重新加载。
 * 缺键保留默认值；其他读取错误或长度不符返回错误，不发布部分缓存。
 * 本模块不自动修改 system_state，也不触发 AP 或串口配置事件。 */
esp_err_t nvs_config_init(void);

/* 宏的底层实现：member_name、offset、field_size 由宏从真实成员生成。
 * 不进行成员名查找；业务代码不得自行构造任意偏移或伪造字段大小。
 * length 必须等于 field_size；字符串必须传完整数组长度。
 * 成员名少于 15 字节时直接作键，否则用 FNV-1a 64 + Base62 生成 10 位键。
 * 仅供任务上下文使用，内部独立加锁；初始化前返回 ESP_ERR_INVALID_STATE。
 * 读取只复制缓存；写入 set+commit 成功后更新缓存，失败返回原始错误。
 * 写入失败时不保证 Flash 中的结果；字段值校验及输入缓冲保护由调用方负责。 */
esp_err_t nvs_config_read_field(const char *member_name, size_t offset, size_t field_size,
                                void *data, size_t length);
esp_err_t nvs_config_write_field(const char *member_name, size_t offset, size_t field_size,
                                 const void *data, size_t length);

/* 每次直接从 NVS 读取，不读取或刷新 RAM 快照；调用方式见 NVS_CONFIG_READ_NVS。
 * 与快照接口使用相同的字段与长度校验、键生成规则及互斥量。
 * 缺键、存储长度不符或读取失败时，输出缓冲保持原值，返回相应错误。
 * 通常在初始化成功后调用；初始化内部在打开句柄后也通过此接口加载字段。 */
esp_err_t nvs_config_read_nvs_field(const char *member_name, size_t offset, size_t field_size,
                                    void *data, size_t length);

/* member 直接填写成员名，不加引号；# 将成员名转换为字符串。
 * offsetof 与 sizeof 在编译期取得偏移和大小，拼错成员名会编译失败。
 * 指针和长度表达式各求值一次；返回 esp_err_t。
 * 示例：NVS_CONFIG_READ(baud_rate, &baud, sizeof(baud))。 */
#define NVS_CONFIG_READ(member, data, length) \
    nvs_config_read_field(#member, offsetof(nvs_config_t, member), \
                         sizeof(((nvs_config_t *)0)->member), (data), (length))
#define NVS_CONFIG_WRITE(member, data, length) \
    nvs_config_write_field(#member, offsetof(nvs_config_t, member), \
                          sizeof(((nvs_config_t *)0)->member), (data), (length))
#define NVS_CONFIG_READ_NVS(member, data, length) \
    nvs_config_read_nvs_field(#member, offsetof(nvs_config_t, member), \
                             sizeof(((nvs_config_t *)0)->member), (data), (length))

#ifdef __cplusplus
}
#endif
#endif
