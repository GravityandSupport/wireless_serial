#ifndef TRANSMIT_SYSTEM_STATE_H
#define TRANSMIT_SYSTEM_STATE_H

#include <stdint.h>
#include <stdbool.h>
#include "wifi_station.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 中继链路模式宏：取值保存于 system_state_t.relay_mode，与接收端同名同义。
 * RELAY_MODE_TCP 为 0，零初始化/未配置时自然回落 TCP 模式。 */
#define RELAY_MODE_TCP 0U
#define RELAY_MODE_UDP 1U

/* 发送端运行参数统一保存在模块内；跨任务访问必须持系统状态锁。 */
typedef struct {
    uint16_t ble_conn_handle; /* 无连接为 BLE_HS_CONN_HANDLE_NONE，0 是合法句柄。 */
    /* 本机 GATT 特征值句柄，由注册回调发布；未注册时为 0。 */
    uint16_t ble_mac_handle;
    uint16_t ble_device_type_handle;
    uint16_t ble_ipv4_handle;
    uint16_t ble_port_handle;
    uint16_t ble_wifi_ssid_handle;
    uint16_t ble_wifi_password_handle;
    uint16_t ble_config_handle;

    /* 最新收到的待应用 UART 参数，事件线程快照后校验并应用；停止位和校验位沿用 BLE/USB CDC 编码。 */
    uint32_t baud_rate;
    uint8_t data_bits; /* 5..8 位。 */
    uint8_t stop_bits; /* 0=1 位、1=1.5 位、2=2 位。 */
    uint8_t parity; /* 0=无、1=奇、2=偶；硬件不支持 Mark/Space。 */

    /* BLE 写入的凭据仅保存在 RAM；先保存 SSID，写入密码时投递 STA 事件。 */
    char ssid[TRANSMIT_WIFI_SSID_MAX_LEN + 1];
    char pass[TRANSMIT_WIFI_PASSWORD_MAX_LEN + 1];
    bool wifi_connected; /* 已关联 AP，并且已取得 IP。 */
    char local_ip[16]; /* 本机 STA 点分 IPv4；未取得 IP 时为 0.0.0.0。 */
    uint16_t local_port; /* 预选并上报的监听端口，主机序；尚未选择时为 0，绑定由 UDP 事件执行。 */
    char remote_ip[16]; /* BLE 配置的目标点分 IPv4。 */
    uint16_t remote_port; /* 目标端口，主机序；0 表示未配置。 */

    /* 中继链路模式：RELAY_MODE_TCP 或 RELAY_MODE_UDP；决定端口上报后触发 TCP/UDP 启动事件
     * 及 UART 数据投递的目标队列。仅保存在 RAM，开机默认 RELAY_MODE_TCP；读写持系统状态锁。 */
    uint8_t relay_mode;
} system_state_t;

/* app_main 在启动 Wi-Fi、UART、BLE 和中继线程之前串行调用；重复调用无操作。 */
esp_err_t system_state_init(void);
/* 静态对象不得释放；必须在 lock/unlock 之间访问，解锁前复制所需字段。 */
system_state_t *system_state_get(void);
/* 仅限任务上下文，初始化后使用，不可递归；持锁期间只做短暂状态读写。 */
void system_state_lock(void);
void system_state_unlock(void);

#ifdef __cplusplus
}
#endif
#endif
