#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 普通任务启动一次：注册 GATT、GAP 回调和主机任务，同步完成后自动广播。
 * 保留现有配对选项和断连重启策略；必须在 Wi-Fi、中继及 UART 初始化后调用。 */
esp_err_t transmit_connect_init(void);

#ifdef __cplusplus
}
#endif
