#include "receiver_udp.h"

/* 旧 UDP/KCP 转发实现已清空，仅保留接口供现有调用方编译、链接。
 * 此处不创建资源、不接入新模块，也不表示数据已发送或监听已启动。 */
esp_err_t receiver_udp_init(void)
{
    /* app_main 使用 ESP_ERROR_CHECK 调用，空初始化正常完成。 */
    return ESP_OK;
}

bool receiver_udp_send_cdc(const uint8_t *data, size_t length)
{
    (void)data;
    (void)length;
    /* 未接收或发送数据，不能向调用方报告成功。 */
    return false;
}

void receiver_udp_refresh_remote(void)
{
}

esp_err_t receiver_udp_start(uint16_t port)
{
    (void)port;
    /* 旧模块已无监听实现，明确返回不支持，避免误报启动成功。 */
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t receiver_udp_stop(uint32_t timeout_ms)
{
    (void)timeout_ms;
    /* 无任务或 socket 需要回收，空停止直接完成。 */
    return ESP_OK;
}
