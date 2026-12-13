#ifndef TRANSMIT_UART_H
#define TRANSMIT_UART_H
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
/* app_main 单线程初始化 UART1 和 select 接收任务，重复调用无操作。 */
esp_err_t transmit_uart_init(void);
/* 普通任务阻塞发送，互斥保护整次调用，禁止 ISR/BLE/Wi-Fi 回调调用。
 * written 可为 NULL；失败时返回已发送数量，调用者只可续发剩余后缀。 */
esp_err_t transmit_uart_send(const uint8_t *data, size_t length, size_t *written);
#endif
