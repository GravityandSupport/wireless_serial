#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 普通任务串行调用，初始化 HID 接收和事件线程；须在系统状态、事件组就绪后启用 USB 前调用。
void data_relay_init(void);

// 事件处理函数在事件线程中串行执行，应避免长时间阻塞。
typedef void (*data_relay_event_handler_t)(void);

// 普通任务调用；空回调返回 false，同一事件重复注册会替换原回调。
// 回调须持续有效；替换不会等待已取出的旧回调执行完成。
bool data_relay_event_register(uint8_t event, data_relay_event_handler_t handler);

// 普通任务调用；成功仅表示已入队，未注册事件、队列满或关闭时返回 false。
// 消费时使用最新注册的回调，事件编号不能按位或组合投递。
bool data_relay_event_push(uint8_t event);

// 将一份 HID 报告复制入队；普通任务调用，调用期间数据须保持有效且不变。
// 成功仅表示已入队；空指针、零长度、超过 64 字节、队列已满或关闭时返回 false。
bool data_relay_hid_push(const uint8_t *data, size_t length);

// 将一份 CDC 数据复制入队；调用期间 data 必须有效且不可被并发修改。
// 返回 true 表示入队成功；空指针、零长度、队列已满或关闭时返回 false。
bool data_relay_cdc_push(uint8_t *data, size_t length);

// 将待发给主机的数据复制到 UDP→CDC 队列；普通任务调用，调用期间数据须保持有效且不变。
// 成功仅表示已入队；空指针、零长度、队列已满或关闭时返回 false，不等待发送完成。
bool data_relay_udp_push(const uint8_t *data, size_t length);

// 普通任务串行调用；IP 为点分 IPv4，端口为主机序，本地 IP 可用 0.0.0.0。
// 重新初始化会等待旧 UDP 收发线程退出，再重建 socket；成功返回 true。
bool data_relay_udp_init(const char *receive_ip, uint16_t receive_port,
                         const char *send_ip, uint16_t send_port);

#ifdef __cplusplus
}
#endif
