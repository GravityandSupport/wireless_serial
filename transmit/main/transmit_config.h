#ifndef TRANSMIT_CONFIG_H
#define TRANSMIT_CONFIG_H
#include "host/ble_hs.h"
#include "../../common/ble_config_protocol.h"
extern uint16_t transmit_config_handle;
/* GATT 读写和 GAP 回调均在 NimBLE 主机任务执行，模块不跨任务共享帧缓冲。 */
int transmit_config_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);
void transmit_config_init(void);
void transmit_config_gap_event(struct ble_gap_event *event);
#endif
