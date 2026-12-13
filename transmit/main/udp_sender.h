#ifndef UDP_SENDER_H
#define UDP_SENDER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#define TRANSMIT_UART_UDP_SIZE 64
#define TRANSMIT_UDP_UART_SIZE 1024
#define TRANSMIT_FORWARD_QUEUE_COUNT 10
/* app_main 单线程初始化两个独立队列和常驻任务；接收任务等待 STA 获取 IP 再绑定端口。 */
esp_err_t udp_sender_init(void);
/* 兼容既有 GATT 写端口入口：更新接收端 IPv4 和主机序端口，不再发送测试数据。 */
esp_err_t udp_sender_start(const char *target_ip, uint16_t port);
/* UART 接收任务非阻塞入队，满时丢新数据，length 为 1..64。 */
bool udp_sender_enqueue_uart(const uint8_t *data, size_t length);
/* 线程安全快照：已成功 bind 的四位端口；尚未就绪时为 0。 */
uint16_t udp_sender_local_port(void);
#endif
