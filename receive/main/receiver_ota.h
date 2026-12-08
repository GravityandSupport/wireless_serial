#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* PC 与设备共同约定的单次 CDC 发送额度；不受 USB 64 字节分包影响。 */
#define RECEIVER_OTA_BUFFER_SIZE 4096

/* USB 安装前调用一次；Flash 操作及 HID 流控回复均由独立任务完成。 */
esp_err_t receiver_ota_init(void);
/* HID 任务调用；开始异步准备 OTA，PC 必须等 READY 后才能发送 CDC。 */
esp_err_t receiver_ota_start(void);
/* HID 任务调用；总长度为固件 bin 字节数，允许末尾 CDC 数据晚于 HID 到达。 */
esp_err_t receiver_ota_finish(uint32_t image_size);
/* CDC 回调调用；仅复制数据，不等待 Flash。超额度或越界将使本轮 OTA 失败。 */
void receiver_ota_receive(const uint8_t *data, size_t length);
