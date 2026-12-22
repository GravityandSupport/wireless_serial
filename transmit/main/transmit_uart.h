#ifndef TRANSMIT_UART_H
#define TRANSMIT_UART_H
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

/* app_main 单线程初始化 UART1 和 select 接收任务，重复调用无操作。 */
esp_err_t transmit_uart_init(void);
/* 校验并零等待入队一组 USB CDC 编码参数；普通任务和 BLE 回调可调用，禁止 ISR。
 * 数据位 5..8、停止位 0/1/2、校验位 0/1/2；Mark/Space 返回 ESP_ERR_NOT_SUPPORTED。
 * ESP_OK 仅代表入队，配置任务排空当前 TX 后应用，执行结果记录日志；队列满返回 ESP_ERR_TIMEOUT。 */
esp_err_t transmit_uart_request_config(uint32_t baud_rate, uint8_t data_bits,
                                      uint8_t stop_bits, uint8_t parity);
/* 普通任务阻塞发送，互斥保护整次调用，禁止 ISR/BLE/Wi-Fi 回调调用。
 * written 可为 NULL；失败时返回已发送数量，调用者只可续发剩余后缀。 */
esp_err_t transmit_uart_send(const uint8_t *data, size_t length, size_t *written);
#ifdef __cplusplus
}
#endif
#endif
