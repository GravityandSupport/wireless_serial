#ifndef RECEIVER_SEND_H
#define RECEIVER_SEND_H

#include <stdbool.h>
#include <stdint.h>
#include "host/ble_gatt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool completed;
    int status;
} receiver_ble_send_context_t;

/* 等待该结构体对应的发送完成，timeout_ms 单位为毫秒，0 表示只查询。
 * 返回 0 表示已有结果：*status=0 成功，非 0 为提交或 GATT 失败状态。
 * 返回 BLE_HS_ETIMEOUT 表示等待超时，不修改 *status，也不取消发送。
 * 完成早于等待仍可获取结果，超时后可以再次等待。
 * 参数无效或未发送返回 BLE_HS_EINVAL；timeout_ms 最大 INT32_MAX-1000。
 * 只能在普通任务等待，不可在 NimBLE 主机任务、回调或 ISR 中阻塞等待。
 * ESP-IDF 条件变量使用实时时钟，等待期间不应调整系统时间。
 */
int receiver_ble_send_wait(receiver_ble_send_context_t *context, uint32_t timeout_ms);

/* 向当前连接的可写特征发送带响应的 GATT Write。
 * value_handle 必须是已发现的 IPv4、端口、SSID 或密码句柄。
 * length 不包含文本结尾 NUL；length=0 时允许 data=NULL。
 * 不排队、不分包，长度不能超过 ATT_MTU-3 或 512 字节。
 * 可在普通任务或 NimBLE 主机任务调用，不可在 ISR 或持有系统状态锁时调用。
 *
 * arg 可传入 generate_uid 初始化后的结构体指针或 NULL。
 * 非 NULL 时原样传给 write_complete，业务 callback 也收到该指针。
 * callback=NULL 仍可等待；arg=NULL 表示不跟踪、不等待。
 * 返回 0 仅表示提交成功；最终状态通过 wait 或 callback 获取。
 * 立即提交失败也会记录结果、唤醒等待，但不调用业务 callback。
 * 同一结构体尚有发送未完成时再次发送返回 BLE_HS_EBUSY。
 *
 * 结构体必须保持有效至回调结束，即使不等待或等待超时也不能提前销毁。
 * 业务 callback 执行后才唤醒等待者；wait 成功返回后可复用结构体。
 * 错误使用 BLE_HS_*，底层提交错误原样返回。
 */
int receiver_ble_send(uint16_t value_handle, const void *data, uint16_t length, receiver_ble_send_context_t *arg);

#ifdef __cplusplus
}
#endif
#endif
