#ifndef RECEIVER_CONFIG_H
#define RECEIVER_CONFIG_H
#include "host/ble_hs.h"
#include "receiver_send.h"
#include "../../common/ble_config_protocol.h"
/* NimBLE 回调内接收一帧二进制配置；验证当前连接，不保留 mbuf 指针。 */
void receiver_config_receive(uint16_t connection, struct os_mbuf *om);
/* 普通任务读取通用配置特征，异步结果复用接收解析路径；返回 NimBLE 错误码。 */
int receiver_config_read(void);
/* 普通任务同步写入，自动组帧；成功返回 true，提交失败、写入失败或等待超时返回 false。
 * 使用发送接口内部的 100 ms 等待，不可在 NimBLE 主机回调中调用；不拆帧，不实现波特率命令。 */
bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length);
#endif
