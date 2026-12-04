#ifndef UDP_SENDER_H
#define UDP_SENDER_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 功能验证：复制目标 IPv4/端口并启动唯一的 UDP 测试任务。
 * 接口立即返回，任务在发送循环前创建一次 Socket，等待 Wi-Fi 获取 IP 后
 * 每隔 1 秒发送测试消息，不接收回复。发送失败时记录错误并继续使用该 Socket。
 * Socket 创建失败则任务退出，可再次调用本接口启动。
 * 再次调用更新目标，不重复创建任务；新目标在下一轮发送时生效。
 * IPv4 需为有效点分十进制且非 0.0.0.0，port 为 1..65535。
 * 可从 GATT 回调调用；不支持 ISR。输入字符串只需在调用期间有效。
 * 返回 ESP_OK 表示任务启动/目标更新成功，不代表 UDP 数据已经送达。
 */
esp_err_t udp_sender_start(const char *target_ip, uint16_t port);

#ifdef __cplusplus
}
#endif
#endif
