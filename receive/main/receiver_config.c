#include "receiver_config.h"
#include "receiver_events.h"
#include "system_state.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "esp_log.h"

void receiver_config_receive(uint16_t connection, struct os_mbuf *om)
{
    uint8_t frame[BLE_CONFIG_FRAME_MAX];
    uint16_t length = OS_MBUF_PKTLEN(om);
    ESP_LOGI("receiver_config", "Configuration RX; connection=%u length=%u",
             (unsigned)connection, (unsigned)length);
    if (length > sizeof(frame) || length < BLE_CONFIG_HEADER_SIZE ||
        ble_hs_mbuf_to_flat(om, frame, sizeof(frame), NULL) != 0) {
        ESP_LOGW("receiver_config", "Invalid general configuration frame");
        return;
    }
    /* 仅打印已成功复制的实际字节；在协议校验前输出，便于定位帧头及长度错误。 */
    ESP_LOG_BUFFER_HEX_LEVEL("receiver_config", frame, length, ESP_LOG_INFO);
    if (!ble_config_frame_valid(frame, length)) {
        ESP_LOGW("receiver_config", "Invalid general configuration frame");
        return;
    }
    ESP_LOGI("receiver_config", "Configuration frame; function=0x%02X data_length=%u",
             (unsigned)frame[3], (unsigned)frame[4]);
    /* 当前仅实现两个 4 字节整数协议；未知功能码不改变系统配置。 */
    if (frame[4] != 4 || (frame[3] != BLE_CONFIG_FUNC_IPV4 && frame[3] != BLE_CONFIG_FUNC_UDP_PORT))
        return;
    const uint8_t *data = frame + BLE_CONFIG_HEADER_SIZE;
    char ipv4[16] = {0};
    uint32_t port = 0;
    if (frame[3] == BLE_CONFIG_FUNC_IPV4) {
        struct in_addr address;
        memcpy(&address.s_addr, data, 4);
        if (address.s_addr == htonl(INADDR_ANY) || address.s_addr == htonl(INADDR_BROADCAST) ||
            IN_MULTICAST(ntohl(address.s_addr)) ||
            inet_ntop(AF_INET, &address, ipv4, sizeof(ipv4)) == NULL) return;
    } else {
        port = ble_config_read_u32(data);
        ESP_LOGI("receiver_config", "Received remote UDP port=%lu", (unsigned long)port);
        if (port < 1000 || port > 9999) return;
    }
    if (frame[3] == BLE_CONFIG_FUNC_IPV4) {
        ESP_LOGI("receiver_config", "Received remote IPv4=%s", ipv4);
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    if (frame[3] == BLE_CONFIG_FUNC_IPV4) {
        memcpy(state->remote_ip, ipv4, sizeof(ipv4));
        /* IP 帧是新一轮端点快照的起点，后续端口到达前暂停向旧端点发送。 */
        state->remote_port = 0;
    } else {
        state->remote_port = (uint16_t)port;
    }
    system_state_unlock();
    if (frame[3] == BLE_CONFIG_FUNC_UDP_PORT){
        esp_err_t rc = receiver_events_post(RECEIVER_EVENT_START_UDP);
        if (rc == ESP_OK) {
            /* 入队成功仅表示事件已投递，实际初始化结果由中继模块记录。 */
            ESP_LOGI("receiver_config", "Start UDP event posted");
        } else {
            ESP_LOGE("receiver_config", "Failed to post start UDP event; rc=%s", esp_err_to_name(rc));
        }
    }
    /* 不在 BLE 回调重启 UDP 或等待网络，由普通事件任务更新既有 socket 的发送目标。 */
    esp_err_t rc = receiver_events_post(RECEIVER_EVENT_UPDATE_REMOTE_ENDPOINT);
    if (rc != ESP_OK) ESP_LOGW("receiver_config", "Endpoint event failed: %s", esp_err_to_name(rc));
}

static int config_read_complete(uint16_t connection, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0 && attr && attr->om) receiver_config_receive(connection, attr->om);
    else ESP_LOGW("receiver_config", "Configuration read status=%d", error->status);
    return 0;
}

int receiver_config_read(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    bool ready = state->ble_gatt_ready && state->ble_connected;
    uint16_t connection = state->ble_conn_handle, handle = state->ble_config_handle;
    system_state_unlock();
    if (!ready || !handle) return BLE_HS_ENOTCONN;
    return ble_gattc_read(connection, handle, config_read_complete, NULL);
}

bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length)
{
    if (!data && length) return false;
    uint8_t frame[BLE_CONFIG_FRAME_MAX];
    size_t frame_length = ble_config_build(frame, function, data, length);
    system_state_lock();
    uint16_t handle = system_state_get()->ble_config_handle;
    system_state_unlock();
    return receiver_ble_send_data(handle, frame, (uint16_t)frame_length);
}
