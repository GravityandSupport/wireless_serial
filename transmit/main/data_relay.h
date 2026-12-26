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
 * 成功仅表示事件编号入队；STA 事件消费时读取最新凭据，其他三个事件暂留分支。 */
bool data_relay_event_push(uint8_t event);
/* 普通任务及 BLE 回调可调用，复制并更新远端 IPv4/主机序端口，不等待网络就绪。
 * 仅更新目标，不清空队列、不更换监听 socket，不在回调中创建或等待线程。 */
esp_err_t data_relay_udp_start(const char *target_ip, uint16_t port);
/* 普通任务零等待入队，调用期间数据须保持有效；非法长度、队列满或关闭返回 false。
 * UART→UDP 每条 1..64 字节；UDP→UART 每条 1..1024 字节；满时丢新数据。 */
bool data_relay_uart_push(const uint8_t *data, size_t length);
bool data_relay_udp_push(const uint8_t *data, size_t length);
/* 获取已成功绑定的本地监听端口快照；未就绪或重建中返回 0。 */
uint16_t data_relay_local_port(void);

#ifdef __cplusplus
}
#endif
