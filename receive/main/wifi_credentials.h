#ifndef RECEIVER_WIFI_CREDENTIALS_H
#define RECEIVER_WIFI_CREDENTIALS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define WIFI_CREDENTIAL_SSID_MAX 32
#define WIFI_CREDENTIAL_PASSWORD_MAX 64

/* 长度以字节计：SSID 1..32；密码为空（开放 AP）、8..63，或 64 位十六进制。
 * 有界检查同时验证结尾 NUL；发送 BLE 数据时不包含结尾 NUL。
 */
static inline bool wifi_credentials_valid(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL) {
        return false;
    }
    size_t ssid_len = strnlen(ssid, WIFI_CREDENTIAL_SSID_MAX + 1);
    size_t pass_len = strnlen(password, WIFI_CREDENTIAL_PASSWORD_MAX + 1);
    return ssid_len > 0 && ssid_len <= WIFI_CREDENTIAL_SSID_MAX &&
           (pass_len == 0 || (pass_len >= 8 && pass_len <= 63) ||
            (pass_len == 64 && strspn(password, "0123456789abcdefABCDEF") == 64));
}

#endif
