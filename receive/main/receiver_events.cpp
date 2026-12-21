#include "receiver_events.h"
#include <chrono>
#include "KeyWaitQueue.h"


/* 按键保存一次性结果，允许回调先于等待方到达。
 * 同键重复 push 覆盖旧值；一个键只允许一个业务等待方独占消费。
 */
static KeyWaitQueue<uint16_t, uint8_t> uint8_event_queue;

static std::chrono::milliseconds queue_duration(uint32_t milliseconds)
{
    /* 明确转换永久等待标记，避免把 UINT32_MAX 当作约 49 天的有限等待。 */
    return milliseconds == UINT32_MAX ? std::chrono::milliseconds::max()
                                    : std::chrono::milliseconds(milliseconds);
}

void receiver_events_uint8_push(uint16_t key, uint8_t value, uint32_t valid_ms)
{
    uint8_event_queue.push(key, value, queue_duration(valid_ms));
}

bool receiver_events_uint8_pop(uint16_t key, uint8_t *value, uint32_t timeout_ms)
{
    if (value == nullptr) {
        return false;
    }
    return uint8_event_queue.pop(key, *value, true, queue_duration(timeout_ms));
}
