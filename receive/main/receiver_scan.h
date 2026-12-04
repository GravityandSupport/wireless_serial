#ifndef RECEIVER_SCAN_H
#define RECEIVER_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "system_state.h"

#ifdef __cplusplus
extern "C" {
#endif

void receiver_scan_init(void);

/* 手动请求一次扫描，duration_ms 范围为 1..INT32_MAX-1 毫秒。
 * 可在普通 FreeRTOS 任务调用，不可在 ISR 调用；操作排入 NimBLE 主机任务。
 * 扫描开始前清空列表、计数和上一轮状态；结束或启动失败后不自动重试。
 * 返回 0 表示请求已入队，并非扫描结束；启动失败通过日志报告。
 * 主机未同步返回 BLE_HS_ENOTSYNCED；已有扫描请求、正在扫描或连接/发现中返回 BLE_HS_EBUSY；
 * 时长无效返回 BLE_HS_EINVAL。被拒绝的调用不会清空列表。
 * 当前接收端在上电及主机重新同步后请求一次 5000 ms 扫描。
 */
int ble_scan_once(uint32_t duration_ms);

/* 复制系统状态中的设备列表，返回实际复制数量；内部加锁。 */
size_t receiver_senders_snapshot(receiver_sender_t *out, size_t capacity);

/* 仅主机任务使用返回的指针；其他任务使用快照接口。 */
const receiver_sender_t *receiver_find_sender(const ble_addr_t *address);

#ifdef __cplusplus
}
#endif
#endif
