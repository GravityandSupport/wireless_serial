#ifndef RECEIVER_SYSTEM_STATE_H
#define RECEIVER_SYSTEM_STATE_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "nimble/ble.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 验证通过的发送端列表容量，满后不覆盖已有条目。 */
#define RECEIVER_MAX_SENDERS 32

#define WIFI_SSID_MAX 32
#define WIFI_PASSWORD_MAX 64

typedef struct {
    ble_addr_t address;          /* BLE 地址及地址类型，不是出厂 MAC 特征值。 */
    int8_t rssi;                 /* 最近收到广播的信号强度，单位 dBm。 */
    char name[32];               /* 匹配的广播设备名，保证以 NUL 结尾。 */
    int64_t last_seen_ms;        /* 最近收到广播的时间，启动后毫秒数。 */
    int64_t last_verified_ms;    /* 最近一次广播名称及 UUID 匹配成功的时间。 */
    uint32_t reports;           /* 本轮匹配的广播报告数，已启用重复过滤。 */
} receiver_sender_t;

/* 系统状态类型在此定义，实际对象只在 system_state.c 中以 static 变量保存。
 * ble_mac 同时保留 BLE 地址类型，val[] 使用 NimBLE 的低字节在前顺序。
 */
typedef struct {
    bool ble_host_ready; /* BLE 主机已同步，可以发起操作。 */
    bool scan_running;   /* 扫描请求已入队或正在扫描。 */
    receiver_sender_t senders[RECEIVER_MAX_SENDERS];
    size_t sender_count;

    ble_addr_t await_ble_mac; // 准备连接到的蓝牙地址，事件组触发后会连接到这上地址的蓝牙

    bool ble_connected;    /* GAP 链路已建立，不代表服务发现成功。 */
    bool ble_connecting;   /* 请求已接受，建链或服务/特征发现尚未结束。 */
    bool ble_gatt_ready;   /* 目标服务及全部七个特征及通用配置订阅发现成功，可以读写。 */
    int ble_connect_status; /* 最近一次连接/发现结果，使用 BLE_HS_* 错误码。 */
    ble_addr_t ble_mac;

    // 蓝牙句柄
    uint16_t ble_conn_handle; /* 无连接为 BLE_HS_CONN_HANDLE_NONE，不能用 0 判断。 */
    /* 下列 GATT 句柄未发现时为 0；特征保存 val_handle，而非声明句柄。 */
    uint16_t ble_service_start_handle;
    uint16_t ble_service_end_handle;
    uint16_t ble_mac_handle;
    uint16_t ble_device_type_handle;
    uint16_t ble_ipv4_handle;
    uint16_t ble_port_handle;
    uint16_t ble_wifi_ssid_handle;
    uint16_t ble_wifi_password_handle;
    uint16_t ble_config_handle; /* 通用配置读/写/indicate 特征值句柄。 */
    uint16_t ble_config_cccd_handle; /* 通用配置订阅描述符，不能假定为 value_handle + 1。 */

    /* 自定义 Wi-Fi 配置，长度以字节计，额外一字节保存结尾 NUL；读写时持状态锁。 */
    char ssid[WIFI_SSID_MAX + 1];
    char pass[WIFI_PASSWORD_MAX + 1];
    bool use_custom_wifi_credentials; /* false：AP 事件中生成随机凭据；true：使用上面的自定义值。 */

    uint16_t local_port; /* 本地udp监听端口号 */

    /* CDC→UDP 的目标 IPv4 文本（点分十进制，最多 15 字符 + NUL）和 UDP 端口；
     * 由通用 BLE 配置的二进制 IP/端口帧赋值，读取/写入时持有系统状态锁。 */
    char remote_ip[16];
    uint16_t remote_port;

    bool dtr_state; /* USB CDC DTR 信号状态，true 表示主机已打开端口。 */
    bool rts_state; /* USB CDC RTS 信号状态，true 表示主机已准备接收数据。 */
    /* 接收端待下发的串口参数；读写持系统状态锁，发送时一次快照全部字段。 */
    uint32_t baud_rate; /* 波特率整数，BLE 发送为 4 字节大端；0 无效，默认 115200。 */
    uint8_t data_bits; /* 数据位数量：5、6、7、8，直接发送数值。 */
    uint8_t stop_bits; /* USB CDC 编码：0=1 位、1=1.5 位、2=2 位；默认 0，宏在 receiver_def.h。 */
    uint8_t parity; /* USB CDC 编码：0=无、1=奇、2=偶、3=Mark、4=Space；默认 0。 */

    bool ota_in_progress; /* OTA 线程启动后为 true，正常结束或请求中断后清零；读写必须持系统状态锁。 */

} system_state_t;

esp_err_t system_state_init(void);

/* 调用者必须持有系统状态锁；清除连接及全部 GATT 句柄和就绪标志。 */
void system_state_clear_ble_handles_locked(void);

/* 返回模块内静态状态对象的指针，生命周期与程序一致，不得释放。
 * 本函数不加锁；通过指针读写状态时，必须遵循以下顺序：
 * system_state_lock();
 * system_state_t *state = system_state_get();
 * ... 读取或修改 state 的字段 ...
 * system_state_unlock();
 * 解锁后不得继续通过该指针访问字段；需要保留数据时应在锁内复制。
 */
system_state_t *system_state_get(void);

/* 仅供任务上下文使用，使用前必须成功调用 system_state_init()。
 * 上锁会一直等待到取得锁；必须由同一任务配对解锁，不支持递归上锁。
 * 持锁期间应只做短暂的状态读写，不执行阻塞操作或调用下方自动加锁接口。
 */
void system_state_lock(void);
void system_state_unlock(void);

#ifdef __cplusplus
}
#endif
#endif
