#ifndef RECEIVER_SYSTEM_STATE_H
#define RECEIVER_SYSTEM_STATE_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "nimble/ble.h"
#include "esp_err.h"
#include "nvs.h"

#ifdef __cplusplus
extern "C" {
#endif


#define WIFI_SSID_MAX 32
#define WIFI_PASSWORD_MAX 64

/* 系统状态类型在此定义，实际对象只在 system_state.c 中以 static 变量保存。
 */
typedef struct {
    ble_addr_t await_ble_mac; // 准备连接到的蓝牙地址，事件组触发后会连接到这上地址的蓝牙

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

/* 在 nvs_flash_init() 成功后、启动访问状态的任务前调用；仅初始化，不自动恢复字段。 */
esp_err_t system_state_init(void);

/* 返回初始化时打开的借用句柄；初始化前为 0，调用方不得关闭。
 * 推荐使用下方宏；直接操作句柄时，必须持有 system_state_lock()，完成后解锁。
 * 原始句柄的 set 操作仍需调用者自行 nvs_commit()。
 */
nvs_handle_t system_state_nvs_get_handle(void);

/* 宏使用的公共实现：offset/size 必须对应完整成员；业务方通常不直接调用。
 * 全程使用 state_mutex 自动加锁，禁止持 system_state_lock() 调用，避免递归死锁。
 * 仅供任务上下文使用；Flash 操作期间其他状态访问会等待，勿在高频路径反复保存。
 * 读取先在临时缓冲中校验长度，成功后才修改 RAM；缺键或长度不符保留原值。
 * 按当前字段的二进制布局存储，字段类型/长度变化需要业务方迁移或更换键名。
 * 多字段调用不构成事务；读取不触发 AP 重启、串口参数下发等业务事件。
 */
esp_err_t system_state_nvs_read_field(const char *key, size_t offset, size_t size);
esp_err_t system_state_nvs_write_field(const char *key, size_t offset, size_t size);

/* 默认以成员名作为键，按 blob 读/写；写入包含 commit，表达式返回 esp_err_t。
 * 例如 SYSTEM_STATE_NVS_WRITE(baud_rate)、SYSTEM_STATE_NVS_READ(baud_rate)。
 * 键名仅允许 1..15 字节，长成员名必须使用 _KEY 版本指定稳定短键：
 * SYSTEM_STATE_NVS_WRITE_KEY(use_custom_wifi_credentials, "custom_wifi")。
 * 不自动选择或恢复任何字段，字符串读回后是否有效由调用方按业务约束校验。
 */
#define SYSTEM_STATE_NVS_READ_KEY(member, key) \
    system_state_nvs_read_field((key), offsetof(system_state_t, member), \
                               sizeof(((system_state_t *)0)->member))
#define SYSTEM_STATE_NVS_WRITE_KEY(member, key) \
    system_state_nvs_write_field((key), offsetof(system_state_t, member), \
                                sizeof(((system_state_t *)0)->member))
#define SYSTEM_STATE_NVS_READ(member) SYSTEM_STATE_NVS_READ_KEY(member, #member)
#define SYSTEM_STATE_NVS_WRITE(member) SYSTEM_STATE_NVS_WRITE_KEY(member, #member)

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
 * 普通调用方持锁期间应只做短暂的状态读写；原生 NVS 操作须持此锁并可能阻塞。
 * 不得在持锁时调用上方自动加锁的字段读写接口。
 */
void system_state_lock(void);
void system_state_unlock(void);

#ifdef __cplusplus
}
#endif
#endif
