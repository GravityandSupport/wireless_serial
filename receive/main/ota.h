#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define OTA_PACKET_SIZE 64 /* 每轮最多发送的原始固件字节数，末包不补零。 */

#ifdef __cplusplus
extern "C" {
#endif

// 开始/结束由同一控制线程串行调用；回收旧线程、同步准备分区并启动两个线程。
// 成功后设置系统 OTA 标志；接收线程直接回复 HID，开始的 READY 仍由控制业务发送。
esp_err_t ota_start(void);
// 关闭两队列，非阻塞请求两线程退出并清除系统 OTA 标志；不能等待当前线程自身。
// 写入线程在当前 Flash 调用结束后释放句柄；下一次开始会先等待旧线程回收。
void ota_abort(void);
// USB CDC 回调调用，非阻塞复制到长度为 1 的接收队列；成功不表示已进入写入队列。
// 空指针、长度无效、队列满/关闭或线程未运行时返回 false，不覆盖已有数据。
bool ota_push(const uint8_t *data, size_t length);
// 先等接收线程排空，再等写入线程排空，均无限等待；校验长度和镜像，设置启动分区。
// 失败返回错误，成功或失败均清除系统 OTA 标志；未运行时返回状态错误，不自动重启。
esp_err_t ota_finish(uint32_t image_size);
// 直接查询两个线程是否有一个正在运行，不另设 active 状态变量。
bool ota_is_active(void);

#ifdef __cplusplus
}
#endif
