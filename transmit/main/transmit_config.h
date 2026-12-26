#ifndef TRANSMIT_CONFIG_H
#define TRANSMIT_CONFIG_H
#include "host/ble_hs.h"
#ifdef __cplusplus
extern "C" {
#endif
/* GATT 读写和 GAP 回调均在 NimBLE 主机任务执行，模块不跨任务共享帧缓冲。 */
int transmit_config_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);
void transmit_config_init(void);
/* 事件线程调用：切回 NimBLE 主机队列，按 IP→端口逐帧确认；全部确认后投递 START_UDP。 */
void transmit_config_send_endpoint(void);
void transmit_config_gap_event(struct ble_gap_event *event);
#ifdef __cplusplus
}
#endif
#endif
