#ifndef RECEIVER_EVENTS_H
#define RECEIVER_EVENTS_H

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 连接及 GATT 特征发现均成功，可以下发 Wi-Fi 配置。 */
#define RECEIVER_EVENT_BLE_READY ((EventBits_t)1U << 0)

/* 通过 BLE 发送本地 AP 接口 IPv4 和 system_state_t.local_port。
 * 投递前须启动 AP、完成 BLE 特征发现并配置非零 local_port。
 */
#define RECEIVER_EVENT_SEND_LOCAL_ENDPOINT ((EventBits_t)1U << 1)

/* 网络初始化完成后启动 UDP 接收任务；使用 local_port，0 时默认 9999。 */
#define RECEIVER_EVENT_START_UDP ((EventBits_t)1U << 2)

/* 连接 system_state_t.await_ble_mac 指定的 BLE 设备；投递前持锁设置地址及类型。
 * 连接条件及返回结果遵循 receiver_connect_device，处理时读取最新地址。
 */
#define RECEIVER_EVENT_CONNECT_BLE ((EventBits_t)1U << 3)

/* HID 请求一次 5000 ms BLE 扫描；调用 ble_scan_once，实际启动结果由扫描模块上报。 */
#define RECEIVER_EVENT_SCAN_BLE ((EventBits_t)1U << 4)

/* USB CDC DTR 实际变化，处理时读取 system_state_t.dtr_state/rts_state。
 * 事件位不携带数据，快速连续变化可能合并，处理函数读取的是最新状态。
 */
#define RECEIVER_EVENT_CDC_DTR_RTS_CHANGED ((EventBits_t)1U << 5)

/* 按当前凭据模式启动 AP；已启动时先停止再启动，成功后继续 BLE 配网下发。 */
#define RECEIVER_EVENT_START_AP ((EventBits_t)1U << 6)

/* 读取 Wi-Fi 驱动当前 AP 配置，通过 BLE 下发实际 SSID 和密码；不读取待应用的自定义值。 */
#define RECEIVER_EVENT_SEND_WIFI_CREDENTIALS ((EventBits_t)1U << 7)

/* BLE 端点变化后刷新 CDC→UDP 目标；不重启本地监听，不清空已有队列。 */
#define RECEIVER_EVENT_UPDATE_REMOTE_ENDPOINT ((EventBits_t)1U << 8)

/* 在 system_state_init 之后、启动事件生产者之前调用，仅用于启动初始化。
 * 创建共享事件组和处理任务，重复初始化无操作。
 */
esp_err_t receiver_events_init(void);

/* 普通任务/NimBLE 回调设置一个或多个已注册的事件位，不可在 ISR 调用。
 * 未初始化返回 ESP_ERR_INVALID_STATE；0 或含未注册位返回 ESP_ERR_INVALID_ARG。
 * 事件位不计数、不携带数据：重复事件可能合并，处理时读取最新系统状态。
 * 事件任务取走事件时自动清除相应位；处理过程中产生的事件留待下一轮。
 *
 * 扩展：在本头文件分配新的用户事件位，在 receiver_events.c 的
 * event_handlers 表中增加处理函数即可，等待掩码会自动汇总。
 * 使用 FreeRTOS 用户事件位，勿占用高 8 位；所有处理函数串行执行，
 * 应采用有界等待，避免长期阻塞后续事件。此事件组由本模块独占消费。
 */
esp_err_t receiver_events_post(EventBits_t events);

#ifdef __cplusplus
}
#endif
#endif
