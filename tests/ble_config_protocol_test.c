/* 无硬件协议测试：直接调用固件共用组帧/校验/整数编解码接口。 */
#include <assert.h>
#include <stdio.h>
#include "../common/ble_config_protocol.h"

int main(void)
{
    uint8_t frame[BLE_CONFIG_FRAME_MAX + 1] = {0};
    const uint8_t ip[] = {192, 168, 4, 2};
    const uint8_t expected_ip[] = {0x42, 0x4c, 0x45, 0x02, 4, 0xc0, 0xa8, 4, 2};
    size_t length = ble_config_build(frame, BLE_CONFIG_FUNC_IPV4, ip, sizeof(ip));
    assert(length == sizeof(expected_ip));
    assert(memcmp(frame, expected_ip, sizeof(expected_ip)) == 0);
    assert(ble_config_frame_valid(frame, length));
    /* 严格拒绝短头、缺数据、多余尾字节及错误头部。 */
    assert(!ble_config_frame_valid(NULL, length));
    for (size_t i = 0; i < length; ++i) assert(!ble_config_frame_valid(frame, i));
    assert(!ble_config_frame_valid(frame, length + 1));
    frame[0] = 0xaa;
    assert(!ble_config_frame_valid(frame, length));
    frame[0] = 'B'; frame[4] = 15;
    assert(!ble_config_frame_valid(frame, length));

    uint8_t data[4];
    const uint8_t expected_port[] = {0x42, 0x4c, 0x45, 0x03, 4, 0, 0, 4, 0xd2};
    ble_config_write_u32(data, 1234);
    length = ble_config_build(frame, BLE_CONFIG_FUNC_UDP_PORT, data, 4);
    assert(length == sizeof(expected_port));
    assert(memcmp(frame, expected_port, sizeof(expected_port)) == 0);
    assert(ble_config_read_u32(frame + BLE_CONFIG_HEADER_SIZE) == 1234);
    /* 包括高位和非对称数值，防止将端口误当 ASCII、16 位或主机序。 */
    const uint32_t values[] = {0, 999, 1000, 9999, 10000, 65535, 0x12345678, UINT32_MAX};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        ble_config_write_u32(data, values[i]);
        assert(ble_config_read_u32(data) == values[i]);
    }
    const uint8_t explicit_big_endian[] = {0x12, 0x34, 0x56, 0x78};
    assert(ble_config_read_u32(explicit_big_endian) == 0x12345678);

    /* 通用帧允许空数据和最大 255 字节，内容中的 NUL/CR/LF 不改变帧长度。 */
    assert(ble_config_build(frame, 0x7f, NULL, 0) == BLE_CONFIG_HEADER_SIZE);
    assert(ble_config_frame_valid(frame, BLE_CONFIG_HEADER_SIZE));
    uint8_t payload[BLE_CONFIG_DATA_MAX];
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)i;
    length = ble_config_build(frame, 0x7f, payload, sizeof(payload));
    assert(length == BLE_CONFIG_FRAME_MAX);
    assert(ble_config_frame_valid(frame, length));
    assert(memcmp(frame + BLE_CONFIG_HEADER_SIZE, payload, sizeof(payload)) == 0);
    assert(!ble_config_frame_valid(frame, length + 1));
    puts("BLE configuration protocol tests passed");
    return 0;
}
