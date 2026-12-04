#ifndef RECEIVER_WIFI_AP_H
#define RECEIVER_WIFI_AP_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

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
