#ifndef RECEIVER_SEND_H
#define RECEIVER_SEND_H

#include <stdbool.h>
#include <stdint.h>
#include "host/ble_gatt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 普通任务同步发送，最多等待写入结果 100 ms；不可在 NimBLE 主机任务、回调或 ISR 调用。
 * 成败结果均按 16 位循环键匹配并独占消费，有效期 100 ms；提交失败、写入失败或超时返回 false。
 * length=0 时允许 data=NULL；超时不取消底层写入，不表示对端一定没有收到。
 */
bool receiver_ble_send_data(uint16_t value_handle, const void *data, uint16_t length);

#ifdef __cplusplus
}
#endif
#endif
