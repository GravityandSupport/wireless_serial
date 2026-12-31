#ifndef TRANSMIT_CONFIG_H
#define TRANSMIT_CONFIG_H
#include <stdbool.h>
#include "host/ble_hs.h"
#ifdef __cplusplus
extern "C" {
#endif
/* GATT 读写和 GAP 回调在 NimBLE 主机任务执行，读取缓存与普通任务发送之间有锁保护。 */
int transmit_config_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);

/* 普通任务发送完整 ATT 值，串行提交并 pop 等待本次结果最多 300 ms（不含发送锁等待）。
 * 不可在 NimBLE 主机任务/回调或 ISR 调用；0 状态不是确认，只有 EDONE 返回 true。
 * length 不超过 BLE_CONFIG_FRAME_MAX；length=0 允许 data=NULL。失败或超时返回 false。
 * 超时不取消底层发送；为避免迟到结果串单，在终态或断连前拒绝下一笔提交。 */
bool transmit_ble_send_data(uint16_t value_handle, const void *data, uint16_t length);
/* 普通任务发送 BLE 通用配置协议，自动组装 BLE + 功能码 + 长度 + 数据并读取特征句柄。
 * length=0 允许 data=NULL；最多 255 字节数据，返回底层 indication 确认结果。
 * 沿用 transmit_ble_send_data 的等待约束，不可在 NimBLE 主机任务/回调或 ISR 调用。 */
bool transmit_config_write(uint8_t function, const uint8_t *data, uint8_t length);
void transmit_config_gap_event(struct ble_gap_event *event);
#ifdef __cplusplus
}
#endif
#endif
