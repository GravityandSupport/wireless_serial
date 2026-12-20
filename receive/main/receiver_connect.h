#ifndef RECEIVER_CONNECT_H
#define RECEIVER_CONNECT_H

#include "host/ble_gap.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 在 NimBLE 初始化后、主机任务启动前调用一次。 */
void receiver_connect_init(void);

/* 通过 HID 上报连接状态；调用前必须释放系统状态锁，不等待主机接收。 */
void send_connection_status(uint8_t status);

/* 由串行事件任务调用；不可并发调用或在 NimBLE 主机回调中阻塞等待。
 * 已连接时先请求断开，通过按键队列等待 DISCONNECT 回调，最多 1000 ms；
 * 回调先清理旧句柄再通知；等待失败返回 BLE_HS_ETIMEOUT，不继续发起新连接。
 * 地址无效返回 BLE_HS_EINVAL；
 * 断开请求失败立即返回 NimBLE 错误，不清理仍在使用的连接句柄。
 * 0 只表示已提交新连接请求，实际连接及七个特征/CCCD 发现结果异步通过 HID 上报。
 */
int receiver_connect_device(const ble_addr_t *address);

/* 仅在主机 reset 回调内调用；清除连接状态及句柄，终结未完成请求。 */
void receiver_connect_on_reset(void);

#ifdef __cplusplus
}
#endif
#endif
