#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 将一份 CDC 数据复制入队；调用期间 data 必须有效且不可被并发修改。
// 返回 true 表示入队成功；空指针、零长度、队列已满或关闭时返回 false。
bool data_relay_cdc_push(uint8_t *data, size_t length);

#ifdef __cplusplus
}
#endif
