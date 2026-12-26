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
esp_err_t data_relay_init(void);
/* 普通任务/NimBLE 回调可调用，禁止 ISR；容量 10，满或关闭时返回 false。
 * 成功仅表示事件编号入队；消费时读取全局状态快照，UART 配置事件暂留分支。 */
bool data_relay_event_push(uint8_t event);
/* 普通任务及 BLE 回调可调用，更新远端 IPv4/主机序端口并投递 UDP 启动事件。
 * 重建由事件线程执行，不在调用者创建或等待线程；队列满返回 ESP_ERR_TIMEOUT。 */
esp_err_t data_relay_udp_start(const char *target_ip, uint16_t port);
/* 普通任务零等待入队，调用期间数据须保持有效；非法长度、队列满或关闭返回 false。
 * UART→UDP 每条 1..64 字节；UDP→UART 每条 1..1024 字节；满时丢新数据。 */
bool data_relay_uart_push(const uint8_t *data, size_t length);
bool data_relay_udp_push(const uint8_t *data, size_t length);
/* 获取已预选并用于 BLE 上报的本地端口；0 表示尚未选择，不代表实际绑定结果。 */
uint16_t data_relay_local_port(void);

#ifdef __cplusplus
}
#endif
