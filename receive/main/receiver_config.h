#ifndef RECEIVER_CONFIG_H
#define RECEIVER_CONFIG_H
#include "host/ble_hs.h"
#include "receiver_send.h"
#include "../../common/ble_config_protocol.h"
#ifdef __cplusplus
extern "C" {
#endif

/* BLE 接收线程解析一帧独立配置；data 仅在调用期间使用，不保留指针。 */
void receiver_config_receive(const uint8_t *data, size_t length);
/* 普通任务读取通用配置特征，异步结果复用接收解析路径；返回 NimBLE 错误码。 */
int receiver_config_read(void);
/* 普通任务同步写入，自动组帧；成功返回 true，提交失败、写入失败或等待超时返回 false。
 * 使用发送接口内部的 100 ms 等待，不可在 NimBLE 主机回调中调用；不拆帧，不实现波特率命令。 */
bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length);
#ifdef __cplusplus
}
#endif
#endif
