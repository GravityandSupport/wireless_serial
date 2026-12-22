#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif_ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRANSMIT_WIFI_SSID_MAX_LEN 32
#define TRANSMIT_WIFI_PASSWORD_MAX_LEN 64

typedef enum {
    TRANSMIT_WIFI_WAITING_CREDENTIALS,
    TRANSMIT_WIFI_CONNECTING,
    TRANSMIT_WIFI_CONNECTED, /* 已关联 AP，尚未取得 IP。 */
    TRANSMIT_WIFI_GOT_IP,
    TRANSMIT_WIFI_DISCONNECTED,
    TRANSMIT_WIFI_FAILED,
} transmit_wifi_state_t;

typedef struct {
    transmit_wifi_state_t state;
    bool ssid_received;
    bool password_received;
    bool connected;
    bool has_ip;
    esp_ip4_addr_t ip;
    esp_ip4_addr_t netmask;
    esp_ip4_addr_t gateway;
    uint16_t disconnect_reason;
    int retry_count;
    esp_err_t last_error;
} transmit_wifi_status_t;

/* NVS 初始化后调用一次；只初始化网络，收到完整凭据后才启动连接。 */
void transmit_wifi_start(void);
/* 凭据复制到模块私有静态 RAM。SSID 1..32 字节；密码为空、8..63 字节，
 * 或 64 位十六进制 PSK。空密码必须显式设置，才能标记 password_received。
 * 两项均更新后自动连接；下一次更换热点也必须重新设置两项，顺序不限。
 * 可在 start 前设置。任务上下文调用，不可从 ISR 调用。 */
esp_err_t transmit_wifi_set_ssid(const char *ssid);
esp_err_t transmit_wifi_set_password(const char *password);
/* 返回副本，避免其他文件直接修改静态缓冲区。size 必须包含结尾 NUL。
 * 尚未收到对应凭据时返回 ESP_ERR_INVALID_STATE。 */
esp_err_t transmit_wifi_get_ssid(char *buffer, size_t size);
esp_err_t transmit_wifi_get_password(char *buffer, size_t size);
esp_err_t transmit_wifi_get_status(transmit_wifi_status_t *status);

#ifdef __cplusplus
}
#endif
