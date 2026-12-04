#ifndef WIRELESS_RECEIVER_H
#define WIRELESS_RECEIVER_H

#include <stddef.h>
#include <stdint.h>
#include "host/ble_gap.h"
#include "receiver_scan.h"
#include "receiver_connect.h"

#ifdef __cplusplus
extern "C" {
#endif



/* Called on the NimBLE host task; do not block. address is valid during this call.
 * status == 0 means both writes were acknowledged, not that Wi-Fi has an IP.
 * Other status values are NimBLE host/ATT errors.
 */
typedef void (*receiver_wifi_sent_cb)(const ble_addr_t *address, int status, void *arg);

/* Send to the ALREADY CONNECTED device read from system_state; no address argument,
 * no implicit connect and no automatic disconnect. Inputs are copied on acceptance.
 * SSID: 1..32 bytes; password: empty, 8..63 bytes, or 64 hex digits. No wire NUL.
 * Normal task context only. 0: queued; final result goes to the optional callback.
 * ENOTCONN: no connection; EBUSY: scanning/connecting/sending; ENOTSYNCED: host
 * not ready; EINVAL: invalid input. GATT discovery must have completed successfully;
 * otherwise its error is returned and no write occurs. Rejected requests do not invoke the callback.
 * Errors use BLE_HS_* codes. arg must remain valid until the callback executes.
 * Uses NimBLE's GATT procedure timeout. A failed second write can leave the SSID
 * updated; retry the complete pair. Sending retains both the BLE link and scan list.
 */
int receiver_send_wifi_credentials(const char *ssid, const char *passwd,
                                   receiver_wifi_sent_cb callback, void *arg);

#ifdef __cplusplus
}
#endif
#endif