#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRANSMIT_WIFI_SSID_MAX_LEN 32
#define TRANSMIT_WIFI_PASSWORD_MAX_LEN 64

/* NVS、系统状态就绪后由 app_main 串行调用；初始化并启动 STA 驱动，不连接 AP。
 * 重复调用不重新初始化；必须早于事件线程和 BLE 生产者。 */
esp_err_t transmit_wifi_init(void);

/* 由 STA 事件线程调用；要求已成功 init，仅断开旧连接、更新配置并调用 connect。
 * 不调用 esp_wifi_start/stop，不等待关联或 DHCP；ESP_OK 仅表示连接请求已提交。
 * SSID 1..32 字节；密码为空、8..63 字节或 64 位十六进制 PSK。 */
esp_err_t transmit_wifi_start(const char *ssid, const char *password);

#ifdef __cplusplus
}
#endif
