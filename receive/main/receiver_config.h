#ifndef RECEIVER_CONFIG_H
#define RECEIVER_CONFIG_H
#include "host/ble_hs.h"
#include "receiver_send.h"
#include "../../common/ble_config_protocol.h"
/* NimBLE 回调内接收一帧二进制配置；验证当前连接，不保留 mbuf 指针。 */
void receiver_config_receive(uint16_t connection, struct os_mbuf *om);
/* 普通任务读取通用配置特征，异步结果复用接收解析路径；返回 NimBLE 错误码。 */
int receiver_config_read(void);
/* 普通任务通用写入口，自动组帧；受协商 MTU 限制，不拆帧。
 * context 生命周期遵循 receiver_ble_send；当前不实现任何波特率命令。 */
int receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length,
                          receiver_ble_send_context_t *context);
#endif
