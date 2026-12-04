#ifndef RECEIVER_UDP_H
#define RECEIVER_UDP_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECEIVER_UDP_DEFAULT_PORT 9999
#define RECEIVER_UDP_BUFFER_SIZE 1024

/* 在 system_state_init 和网络初始化完成后，从普通任务调用，不可在 ISR 调用。
 * 绑定所有本地 IPv4 接口的 port（1..65535），创建 select 接收任务。
 * 收到数据后记录来源和文本内容，不回复数据。
 * 单个报文最多接收 RECEIVER_UDP_BUFFER_SIZE 字节，超出部分由 UDP 丢弃。
 * 返回 ESP_OK 表示绑定及任务创建成功。
 * 相同端口重复启动返回 ESP_OK，不重复创建；运行中更换端口返回
 * ESP_ERR_INVALID_STATE。绑定/Socket 错误返回 ESP_FAIL，资源不足返回
 * ESP_ERR_NO_MEM。任务遇到不可恢复错误时关闭 Socket，允许再次启动。
 */
esp_err_t receiver_udp_start(uint16_t port);

#ifdef __cplusplus
}
#endif
#endif
