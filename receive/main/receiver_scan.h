#ifndef RECEIVER_SCAN_H
#define RECEIVER_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "system_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* C 接口，普通任务调用，不可在 ISR 调用；duration_ms 为 1..INT32_MAX-1 毫秒。
 * 时长有效后先清空地址列表，再推断地址类型并直接请求被动扫描，不自动重试。
 * 返回 0 表示扫描已启动，并非扫描结束；失败返回 NimBLE 错误码。
 * 名称及服务 UUID 匹配的地址追加到列表并通过 HID 上报，结束时上报完成状态。
 */
int ble_scan_once(uint32_t duration_ms);


#ifdef __cplusplus
}
#endif
#endif
