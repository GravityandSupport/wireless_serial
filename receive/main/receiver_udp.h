#ifndef RECEIVER_UDP_H
#define RECEIVER_UDP_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECEIVER_CDC_UDP_PACKET_SIZE 64 /* CDC→UDP 单条数据上限，与 USB CDC 读取块一致。 */
#define RECEIVER_CDC_UDP_QUEUE_LENGTH 10 /* CDC→UDP 待发送条数，不含发送任务持有的一条。 */
#define RECEIVER_UDP_CDC_PACKET_SIZE 1024 /* UDP→CDC 单条数据上限，保持既有 UDP 接收大小。 */
#define RECEIVER_UDP_CDC_QUEUE_LENGTH 10 /* UDP→CDC 待发送条数，不含发送任务持有的一条。 */

/* app_main 在 system_state_init 后、启用 USB/BLE/网络事件前单线程调用。
 * 创建 KCP 会话、两个独立 FreeRTOS 队列和对应常驻发送任务；重复调用无操作，不启动 Wi-Fi/socket。
 * 任意资源创建失败返回 ESP_ERR_NO_MEM，回收本次临时资源，可在启动阶段再次调用。
 * 成功后队列和发送任务不销毁，停止/重启 UDP 接收不会清空排队及在途数据。
 */
esp_err_t receiver_udp_init(void);

/* TinyUSB CDC 普通任务回调中调用，将非 OTA 数据按值复制到 CDC→UDP 队列。
 * 不可在 ISR 调用；零等待，队列满、未初始化、空数据或超过 64 字节返回 false。
 * 成功只表示已入队，不保证 KCP 已确认，更不表示 PC/UART 已消费；网络未就绪时发送任务保留当前数据重试。
 */
bool receiver_udp_send_cdc(const uint8_t *data, size_t length);

/* 事件任务从系统状态复制最新 BLE 端点，不重启本地监听；在途数据下次重试使用新目标。 */
void receiver_udp_refresh_remote(void);

/* 初始化队列和网络后从普通任务调用，绑定所有本地 IPv4 接口的 port（1..65535）。
 * 从 system_state_t.remote_ip/remote_port 快照 CDC→UDP 目标；未配置时仅等待，不丢队头。
 * 只创建 select 接收任务，两个方向的常驻发送任务已由 receiver_udp_init 创建。
 * 接收任务通过 ikcp_input 解码，KCP 完整消息零等待入 UDP→CDC 队列；队列满时暂停取消息，
 * 由 KCP 接收窗口背压，不丢弃已确认消息。底层会发送 KCP ACK/重传/窗口探测。
 * UDP 负载上限 1200 字节，应用 KCP 消息上限 1024 字节；不再接受裸 UDP 应用数据。
 * KCP 会话保留在 RAM，stop/start 不释放；任一设备重启需两端一起重建会话。
 * 启动前先等待旧接收任务退出（最多 1000 ms），失败则不创建新任务；不清空队列。
 * 参数无效返回 ESP_ERR_INVALID_ARG，未初始化返回 ESP_ERR_INVALID_STATE，资源不足返回
 * ESP_ERR_NO_MEM；其余 socket/绑定错误返回 ESP_FAIL。ESP_OK 表示绑定及接收任务创建成功。
 */
esp_err_t receiver_udp_start(uint16_t port);

/* Task_RequestStop + eventfd 唤醒 select，Task_Join 确认退出后 Task_Destroy。
 * timeout_ms 为毫秒，0 立即检查；超时保留上下文供后续 stop/start 回收，不强删任务。
 * 只关闭接收 socket，不停止发送任务，不删除/重置队列，发送任务中的在途数据也保留。
 * 返回 ESP_OK 表示已退出或尚未启动，超时 ESP_ERR_TIMEOUT，其余退出错误 ESP_FAIL。
 * 普通任务调用，不可从 UDP 接收任务自身调用；start/stop 由 lifecycle_lock 串行化。
 */
esp_err_t receiver_udp_stop(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
#endif
