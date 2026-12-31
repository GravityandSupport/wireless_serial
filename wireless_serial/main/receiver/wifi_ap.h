#ifndef RECEIVER_WIFI_AP_H
#define RECEIVER_WIFI_AP_H

#include "esp_err.h"
#include <stdbool.h>

#define WIFI_CREDENTIAL_SSID_MAX 32 /* SSID 最大字节数，不含结尾 NUL。 */
#define WIFI_CREDENTIAL_PASSWORD_MAX 64 /* 密码最大字节数，64 字节时仅允许十六进制 PSK。 */
#define WIFI_AUTO_CREDENTIAL_LENGTH 8 /* 自动 SSID、密码的可见 ASCII 字符数，不含结尾 NUL。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 有界校验：SSID 1..32 字节；密码为空、8..63 字节或 64 位十六进制，均须 NUL 结尾。 */
bool wifi_credentials_valid(const char *ssid, const char *password);

/* 生成本次 AP 使用的随机凭据；两个缓冲区均须有效且至少容纳 8 字节内容及结尾 NUL。 */
void receiver_wifi_ap_generate_credentials(char *ssid, char *password);

/* NVS must already be initialized. Call from a normal task, not an ISR.
 * SSID: 1..32 bytes. Password: empty (open AP), 8..63 bytes, or 64 hex digits.
 * Starts an AP with DHCP, channel 1 and up to 4 stations. Credentials stay in RAM.
 * Calling start while running returns ESP_ERR_INVALID_STATE; stop before changing
 * credentials. These two APIs serialize concurrent calls internally.
 */
esp_err_t receiver_wifi_ap_start(const char *ssid, const char *passwd);

/* Idempotent. Stops the AP; retains initialization for a subsequent start. */
esp_err_t receiver_wifi_ap_stop(void);

#ifdef __cplusplus
}
#endif
#endif
