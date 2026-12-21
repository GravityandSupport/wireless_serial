#ifndef BLE_CONFIG_PROTOCOL_H
#define BLE_CONFIG_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
/* 协议宏统一在 receiver_def.h 维护，两端通过本头文件引用同一份定义。 */
#include "../receive/main/receiver_def.h"

static inline bool ble_config_frame_valid(const uint8_t *frame, size_t length)
{
    return frame && length >= BLE_CONFIG_HEADER_SIZE &&
           frame[0] == 'B' && frame[1] == 'L' && frame[2] == 'E' &&
           length == BLE_CONFIG_HEADER_SIZE + (size_t)frame[4];
}

/* 业务 32 位整数统一使用大端，避免两端各自实现移位/字节序规则。 */
static inline uint32_t ble_config_read_u32(const uint8_t data[4])
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | data[3];
}

static inline void ble_config_write_u32(uint8_t data[4], uint32_t value)
{
    data[0] = (uint8_t)(value >> 24); data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8); data[3] = (uint8_t)value;
}

/* 调用者保证 frame 至少为 HEADER_SIZE + length 字节，非空数据指针有效。 */
static inline size_t ble_config_build(uint8_t *frame, uint8_t function,
                                     const void *data, uint8_t length)
{
    frame[0] = 'B'; frame[1] = 'L'; frame[2] = 'E';
    frame[3] = function; frame[4] = length;
    if (length) memcpy(frame + BLE_CONFIG_HEADER_SIZE, data, length);
    return BLE_CONFIG_HEADER_SIZE + (size_t)length;
}
#endif
