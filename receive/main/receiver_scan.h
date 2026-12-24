#ifndef RECEIVER_SCAN_H
#define RECEIVER_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "system_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* BLE 主机同步后启动扫描线程；每次等待 30 秒，超时且无连接时扫描 2500 ms。 */
void receiver_scan_init(void);

/* 普通任务调用，不可在 ISR 调用；唤醒扫描线程，不检查当前连接句柄。
 * 启动结果由扫描线程通过 HID 上报；设备地址及扫描完成上报保持不变。
 */
void receiver_scan_request(void);


#ifdef __cplusplus
}
#endif
#endif
