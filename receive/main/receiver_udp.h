#ifndef RECEIVER_UDP_H
#define RECEIVER_UDP_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECEIVER_UDP_BUFFER_SIZE 1024

/* 普通任务阻塞停止 UDP 接收任务；未运行（active_socket == -1）直接返回 ESP_OK。
 * 使用 eventfd 唤醒 select，等待任务清理结束后的条件变量广播；timeout_ms 为等待毫秒数。
 * 返回 ESP_OK 表示接收任务已退出，ESP_ERR_TIMEOUT 表示等待超时，其他退出错误返回 ESP_FAIL。
 * 超时不强制删除任务，退出请求仍可能随后生效；不停止 CDC 发送任务，也不清空环形缓冲。
 * 不可从 UDP 接收任务自身调用。
 */
esp_err_t receiver_udp_stop(uint32_t timeout_ms);

/* 在 system_state_init 和网络初始化完成后，从普通任务调用，不可在 ISR 调用。
 * 绑定所有本地 IPv4 接口的 port（1..65535），创建 select 接收任务及独立 CDC 发送任务。
 * 接收数据按顺序写入 10 槽环形缓冲并通知发送任务，不等待 USB，不回复 UDP 数据。
 * 发送任务按同样顺序排空缓冲；USB 忙/未就绪时保留队头重试，无新 UDP 包也会继续发送。
 * 缓冲满时丢弃新包，不覆盖未发送数据；已提交 USB 的数据不代表 PC 已接收。
 * 单个报文最多接收 RECEIVER_UDP_BUFFER_SIZE 字节，超出部分由 UDP 丢弃。
 * 返回 ESP_OK 表示绑定及任务创建成功。
 * 启动前先按停止接口逻辑等待旧接收任务退出（最多 1000 ms），失败立即返回，不创建新任务。
 * 相同端口重复启动也会先退出旧任务再启动；绑定/Socket 错误返回 ESP_FAIL，资源不足返回
 * ESP_ERR_NO_MEM。接收任务不可恢复错误时关闭 Socket，允许再次启动；发送任务保留并排空旧数据。
 */
esp_err_t receiver_udp_start(uint16_t port);

#ifdef __cplusplus
}
#endif
#endif
