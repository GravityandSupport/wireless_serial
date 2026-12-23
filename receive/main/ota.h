#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define OTA_PACKET_SIZE 2048 /* 每个确认块的固件字节数；USB CDC 仍可拆为多次回调。 */

#ifdef __cplusplus
extern "C" {
#endif

// 开始/结束由同一控制线程串行调用；回收旧线程、同步准备分区并启动两个线程。
// 成功后由控制业务设置系统 OTA 标志并回复 READY；仅保留分区写入线程。
esp_err_t ota_start(void);
// 关闭写入队列，非阻塞请求写入线程退出并清除系统 OTA 标志；不能等待当前线程自身。
// 写入线程在当前 Flash 调用结束后释放句柄；下一次开始会先等待旧线程回收。
void ota_abort(void);
// USB CDC 回调将数据追加到当前块 vector，不发送逐个 USB 包的确认。
// 当前块最多 2048 字节；超额标记整块无效，等待封口时统一请求重发，不回退中继。
bool ota_push(const uint8_t *data, size_t length);
// 控制线程收到 PC→设备 2010/05 后调用：按声明长度（1..2048）非阻塞复制进 write_queue。
// 成功/失败均清空当前接收块；返回 true 回复 00，返回 false 回复 01，主机重发整块。
bool ota_commit_block(uint32_t length);
// 等写入线程排空，校验当前块已全部确认、总长度和镜像，设置启动分区。
// 失败返回错误，成功或失败均清除系统 OTA 标志；未运行时返回状态错误，不自动重启。
esp_err_t ota_finish(uint32_t image_size);
// 直接查询写入线程是否运行，不另设 active 状态变量。
bool ota_is_active(void);

#ifdef __cplusplus
}
#endif
