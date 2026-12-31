#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "transmit_def.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRANSMIT_UART_UDP_SIZE 512
#define TRANSMIT_UDP_UART_SIZE 1024
#define TRANSMIT_FORWARD_QUEUE_COUNT 10

/* app_main 串行调用，在 UART/BLE 生产者启动前建立中继消费线程；重复调用无操作。
 * 与接收端一致采用 SafeThread 和有界队列；两方向独立保留一份在途数据。 */
esp_err_t transmit_relay_init(void);
/* 普通任务/NimBLE 回调可调用，禁止 ISR；容量 10，满或关闭时返回 false。
 * 成功仅表示事件编号入队；消费时读取全局状态快照，UART 配置事件暂留分支。 */
bool transmit_relay_event_push(uint8_t event);
/* USB HID 回调经顶层 usb_device.c 按角色调用；复制整份报告入 HID 队列，由 hid_receive_task 消费。
 * 发送端 HID 仅承载 OTA 配置帧；空指针、零长度或队列满/关闭时返回 false。 */
bool transmit_relay_hid_push(const uint8_t *data, size_t length);
/* 普通任务及 BLE 回调可调用，更新远端 IPv4/主机序端口并投递 UDP 启动事件。
 * 重建由事件线程执行，不在调用者创建或等待线程；队列满返回 ESP_ERR_TIMEOUT。 */
esp_err_t data_relay_udp_start(const char *target_ip, uint16_t port);
/* 普通任务串行调用（事件线程）；remote_ip 为点分 IPv4，端口为主机序。
 * 停止旧 TCP 线程、清空残留队列后启动客户端任务，由其异步连接 remote_ip:remote_port
 * 并自动重连；参数非法或未配置时返回 false，等待下一次启动事件。 */
bool transmit_relay_tcp_init(const char *remote_ip, uint16_t remote_port);
/* 普通任务零等待入队，调用期间数据须保持有效；非法长度、队列满或关闭返回 false。
 * UART→网络按中继模式单路投递：UDP 模式入 UDP 队列，TCP 模式入 TCP 队列；满时丢新数据。
 * UART→UDP 每条 1..64 字节；UDP/TCP→UART 每条 1..1024 字节。 */
bool data_relay_uart_push(const uint8_t *data, size_t length);
bool transmit_relay_udp_push(const uint8_t *data, size_t length);
/* TCP 客户端接收线程调用，把远端数据复制入 TCP→UART 队列；普通任务也可调用。
 * 调用期间数据须保持有效；空指针、零长度、队列满或关闭时返回 false，不等待消费。 */
bool transmit_relay_tcp_push(const uint8_t *data, size_t length);
/* 获取已预选并用于 BLE 上报的本地端口；0 表示尚未选择，不代表实际绑定结果。 */
uint16_t data_relay_local_port(void);

#ifdef __cplusplus
}
#endif
