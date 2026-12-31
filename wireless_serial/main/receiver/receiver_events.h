#ifndef RECEIVER_EVENTS_H
#define RECEIVER_EVENTS_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif


/* 本机按键队列事件：NimBLE 断开回调→连接任务，值无效（填 0），只按键等待。
 * 这是独立等待队列的键，不能传给 receiver_relay_event_push。
 */
#define RECEIVER_WAIT_EVENT_BLE_DISCONNECTED ((uint16_t)1U)

/* 普通任务/NimBLE 回调投递；同键覆盖旧值，valid_ms 为有效期（毫秒），
 * UINT32_MAX 表示永不过期。内部使用互斥锁，不可在 ISR 调用。
 */
void receiver_events_uint8_push(uint16_t key, uint8_t value, uint32_t valid_ms);

/* 按键独占取走结果；同键只能有一个等待方。value 不可为空，失败时不改值。
 * timeout_ms：0 非阻塞，UINT32_MAX 永久等待，其余为毫秒；返回是否取到。
 * 阻塞等待不可在 NimBLE 主机回调内执行，否则主机无法产生待等待的结果。
 */
bool receiver_events_uint8_pop(uint16_t key, uint8_t *value, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
