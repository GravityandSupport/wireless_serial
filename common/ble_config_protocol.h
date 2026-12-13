#ifndef BLE_CONFIG_PROTOCOL_H
#define BLE_CONFIG_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
/* 通用配置帧：ASCII 帧头 BLE(42 4C 45) + 功能码 + 数据长度 + 二进制数据。
 * 长度只计算数据，不含 5 字节头；一个 ATT 值为一帧，不做拼接或尾部填充。 */
#define BLE_CONFIG_HEADER_SIZE 5
#define BLE_CONFIG_DATA_MAX 255
#define BLE_CONFIG_FRAME_MAX (BLE_CONFIG_HEADER_SIZE + BLE_CONFIG_DATA_MAX)
/* 发送端→接收端：STA IPv4，4 字节网络顺序地址，不是 ASCII 文本。 */
#define BLE_CONFIG_FUNC_IPV4 0x02
/* 发送端→接收端：UDP 接收端口，4 字节无符号大端整数，有效值 1000..9999。 */
#define BLE_CONFIG_FUNC_UDP_PORT 0x03
/* UUID 33333333-2222-2222-1111-111100000006，沿用既有服务中的 UUID 编号。 */
#define BLE_CONFIG_UUID_INIT BLE_UUID128_INIT(0x06, 0, 0, 0, 0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33)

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
