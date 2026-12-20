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

/* 普通业务任务调用，不可在 NimBLE 主机回调中阻塞等待；地址包含扫描列表中的 MAC 和地址类型。
 * 已连接时先请求断开，每隔 10 ms 轮询一次，最多 10 次；断开后继续检查并连接。
 * 0 仅表示已接受；最终结果记录在 system_state_t.ble_connect_status 中。
 * EINVAL: 地址无效；ENOTSYNCED: 主机未就绪；ENOENT: 不在 senders 中；
 * EBUSY: 正在扫描、连接/发现；EALREADY: 轮询结束仍未断开。错误均为 BLE_HS_*。
 * 接受请求后先清空全部旧句柄，再排入主机任务连接；失败的请求不清空状态。
 * 建链后发现 gatt_svr_svc_uuid 服务及其六个特征，完成后更新就绪状态。
 * 调试阶段在发现成功后自动下发系统状态中的 SSID、密码：先确认 SSID，
 * 再发送密码，必要时协商 MTU。下发结果记录日志，不代表已获得 Wi-Fi IP。
 * ble_connect_status 表示连接/发现结果，不表示 Wi-Fi 配置下发结果。
 * 找不到服务/特征将状态记录为 ENOENT，清除 GATT 句柄并禁止写入，
 * 特征不完整时主动请求断开，链路状态由 DISCONNECT 回调更新；其他发现失败保留链路。
 * ble_connected 与 ble_gatt_ready 分别表示链路和业务就绪。
 */
int receiver_connect_device(const ble_addr_t *address);

/* 仅在主机 reset 回调内调用；清除连接状态及句柄，终结未完成请求。 */
void receiver_connect_on_reset(void);

#ifdef __cplusplus
}
#endif
#endif
