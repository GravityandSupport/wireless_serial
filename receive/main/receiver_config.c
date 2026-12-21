#include "receiver_config.h"
#include "data_relay.h"
#include "system_state.h"
#include "esp_log.h"

static int config_read_complete(uint16_t connection, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0 && attr && attr->om) {
        /* 读取响应与通知共用接收队列，协议解析统一交给 BLE 接收线程。 */
        if (!data_relay_ble_push(attr->om)) {
            ESP_LOGW("receiver_config", "Configuration read enqueue failed");
        }
    } else {
        ESP_LOGW("receiver_config", "Configuration read status=%d", error->status);
    }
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
