#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 普通任务串行调用，初始化 HID 接收和事件线程；须在系统状态就绪后、启用 USB 前调用。
void receiver_relay_init(void);

// 普通任务调用；成功仅表示已入队，队列满或关闭时返回 false。
// 事件编号在 receiver_def.h 定义，不能按位或组合投递；未知事件消费时忽略。
bool receiver_relay_event_push(uint8_t event);

struct os_mbuf;

// 普通任务同步写入 BLE 通用配置，内部直接组帧；不可从 NimBLE 主机回调或 ISR 调用。
// length=0 允许 data=NULL；不拆分长写，使用底层发送接口的 100 ms 等待并返回其成败。
bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length);

// 普通任务调用：持锁快照 system_state_t 的串口参数，解锁后同步发送 0x01 配置帧。
// 波特率为 0、数据位不在 5..8、停止位不在 0..2 或校验位不在 0..4 时返回 false。
// 停止位/校验位沿用 USB CDC 编码，枚举宏在 receiver_def.h，不使用 ESP-IDF UART 枚举值。
// 其余返回底层 BLE 写入结果；ATT 确认不代表发送端已应用 UART 参数，不可在 BLE 回调或 ISR 中等待。
bool receiver_send_uart_config(void);

// 将一份 BLE 通知或指示复制为字节向量入队，不保留 mbuf 指针。
// 成功仅表示已入队；空指针、空数据、超过通用配置帧上限、复制失败或队列满时返回 false。
// 普通任务及 NimBLE 回调可调用，不等待队列腾出空间；接收线程由启动蓝牙接收事件启动。
bool receiver_relay_ble_push(const struct os_mbuf *om);

// 将一份 HID 报告复制入队；普通任务调用，调用期间数据须保持有效且不变。
// 成功仅表示已入队；空指针、零长度、超过 64 字节、队列已满或关闭时返回 false。
bool receiver_relay_hid_push(const uint8_t *data, size_t length);

// 将一份 CDC 数据复制入队；调用期间 data 必须有效且不可被并发修改。
// 按当前中继模式（system_state_t.relay_mode）只投递 UDP 或 TCP 发送队列之一。
// 对应队列入队成功返回 true；空指针、零长度、队列已满或关闭时返回 false。
bool receiver_relay_cdc_push(uint8_t *data, size_t length);

// 将待发给主机的数据复制到 UDP→CDC 队列；普通任务调用，调用期间数据须保持有效且不变。
// 成功仅表示已入队；空指针、零长度、队列已满或关闭时返回 false，不等待发送完成。
bool receiver_relay_udp_push(const uint8_t *data, size_t length);

// 将待发给主机的数据复制到 TCP→CDC 队列；普通任务调用，调用期间数据须保持有效且不变。
// 成功仅表示已入队；空指针、零长度、队列已满或关闭时返回 false，不等待发送完成。
bool receiver_relay_tcp_push(const uint8_t *data, size_t length);

// 普通任务串行调用；IP 为点分 IPv4，端口为主机序，本地 IP 可用 0.0.0.0。
// 重新初始化会等待旧 UDP 接收及 CDC 收发线程退出，再重建 socket 并启动，成功返回 true。
bool receiver_relay_udp_init(const char *receive_ip, uint16_t receive_port,
                         const char *send_ip, uint16_t send_port);

// 普通任务串行调用；IP 为点分 IPv4，端口为主机序，本地 IP 可用 0.0.0.0。
// TCP 服务端仅维护单个客户端，新连入替换旧连接；重新初始化会等待旧 TCP 收发线程退出、
// 断开旧客户端并重建监听 socket，成功返回 true，不影响 UDP 链路。
bool receiver_relay_tcp_init(const char *listen_ip, uint16_t listen_port);

#ifdef __cplusplus
}
#endif
