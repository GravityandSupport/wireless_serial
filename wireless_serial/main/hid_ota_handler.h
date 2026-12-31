#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* HID OTA 帧公共处理函数：接收端与发送端的 hid_receive_task 在收到
 * RECEIVER_HID_FUNC_OTA 主功能码时调用本函数，传入已解析的子功能码和数据。
 * 函数内部串行处理 START/BLOCK_END/FINISH 三个子功能码，未知子功能码忽略；
 * 所有 HID 回复（READY/逐块确认/完成/失败）由本函数统一发送，调用方不再回复。
 * 仅普通任务可调用；FINISH 成功后函数内延迟 3 秒自动重启设备。 */
void hid_ota_handle(uint8_t sub_function_code, const uint8_t *data, uint8_t data_length);

#ifdef __cplusplus
}
#endif
