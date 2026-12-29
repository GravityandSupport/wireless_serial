#include "transmit_config.h"
#include "data_relay.h"
#include "system_state.h"
#include "esp_log.h"
#include <chrono>
#include <mutex>
#include <string.h>
#include "../../common/ble_config.h"
#include "../../receive/main/KeyWaitQueue.h"

static const char *TAG = "transmit_config";
static KeyWaitQueue<uint16_t, uint8_t> send_result_queue;
// 发送函数串行执行，与 NOTIFY_TX 回调共用同一个结果键。
static constexpr uint16_t SEND_RESULT_KEY = 1;

static constexpr uint32_t SEND_WAIT_MS = 300;

/* 校验发送端收到的一份完整 ATT 配置帧；不接受尾部填充或跨 ATT 拼帧。 */
static bool ble_config_frame_valid(const uint8_t *frame, size_t length)
{
    return frame && length >= BLE_CONFIG_HEADER_SIZE &&
           frame[0] == 'B' && frame[1] == 'L' && frame[2] == 'E' &&
           length == BLE_CONFIG_HEADER_SIZE + (size_t)frame[4];
}

bool transmit_ble_send_data(uint16_t value_handle, const void *data, uint16_t length)
{
    static std::mutex send_mutex;
    if (value_handle == 0 || (data == nullptr && length != 0) || length > BLE_CONFIG_FRAME_MAX) {
        ESP_LOGW(TAG, "[状态] indication 参数无效，attr=%u length=%u", value_handle, length);
        return false;
    }
    std::lock_guard<std::mutex> send_lock(send_mutex);

    system_state_lock();
    const uint16_t connection = system_state_get()->ble_conn_handle;
    system_state_unlock();

    if (connection == BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGW(TAG, "[状态] indication 未提交：BLE 未连接");
        return false;
    }

    // 固定键提交前清理旧结果；超时不取消底层发送，迟到回调无法区分发送批次。
    send_result_queue.clear();
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, length);
    const int rc = om != nullptr ? ble_gatts_indicate_custom(connection, value_handle, om) : -1;
    if (rc != 0) {
        ESP_LOGW(TAG, "[状态] indication 提交失败，conn=%u attr=%u rc=%d", connection, value_handle, rc);
        return false;
    }
    ESP_LOGI(TAG, "[状态] indication 已提交，conn=%u attr=%u length=%u，等待确认 %lu ms",
             connection, value_handle, length, (unsigned long)SEND_WAIT_MS);

    uint8_t result = 0;
    // 回调允许先于 pop 到达；独占取走确认结果，未收到确认则等待超时。
    const bool received = send_result_queue.pop(SEND_RESULT_KEY, result, true, std::chrono::milliseconds(SEND_WAIT_MS));
    if (!received) {
        ESP_LOGW(TAG, "[状态] indication 等待确认超时，conn=%u attr=%u，底层发送结果尚未确定", connection, value_handle);
    } else {
        ESP_LOGI(TAG, "[状态] indication 等待结束，conn=%u attr=%u result=%u", connection, value_handle, result);
    }
    return received && result == 1;
}

bool transmit_config_write(uint8_t function, const uint8_t *data, uint8_t length)
{
    if (data == nullptr && length != 0) return false;
    // 与接收端保持相同帧格式，长度字段只计算数据，不包含 5 字节头部。
    uint8_t frame[BLE_CONFIG_FRAME_MAX];
    frame[0] = 'B';
    frame[1] = 'L';
    frame[2] = 'E';
    frame[3] = function;
    frame[4] = length;
    if (length != 0) memcpy(frame + BLE_CONFIG_HEADER_SIZE, data, length);
    const uint16_t frame_length = BLE_CONFIG_HEADER_SIZE + static_cast<uint16_t>(length);
    system_state_lock();
    const uint16_t handle = system_state_get()->ble_config_handle;
    system_state_unlock();
    // 等待确认前释放状态锁，沿用底层发送函数的串行和等待结果机制。
    return transmit_ble_send_data(handle, frame, frame_length);
}

void transmit_config_gap_event(struct ble_gap_event *event)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: // 蓝牙连接成功
        if (event->connect.status == 0) {
            system_state_lock();
            system_state_get()->ble_conn_handle = event->connect.conn_handle;
            system_state_unlock();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        system_state_lock();
        system_state_get()->ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        system_state_unlock();
        break;
    }
    case BLE_GAP_EVENT_NOTIFY_TX: {
        system_state_lock();
        const uint16_t attr_handle = system_state_get()->ble_config_handle;
        system_state_unlock();
        if (event->notify_tx.attr_handle == attr_handle && event->notify_tx.indication) {
            // status=0 仅表示发送阶段；只有 EDONE 才是当前实现接受的对端确认。
            ESP_LOGI(TAG, "[状态] 配置 indication 回调，conn=%u attr=%u status=%d（0=发送阶段，EDONE=%d=确认完成）",
                     event->notify_tx.conn_handle, attr_handle, event->notify_tx.status, BLE_HS_EDONE);
            if (event->notify_tx.status == BLE_HS_EDONE) {
                send_result_queue.push(SEND_RESULT_KEY, uint8_t{1}, std::chrono::milliseconds(SEND_WAIT_MS));
            }
        }
        break;
    }
    default:
        break;
    }
}

int transmit_config_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    // 跨 GATT 回调保留最后写入的完整帧，首次写入前长度为 0。
    static uint8_t value[BLE_CONFIG_FRAME_MAX];
    static uint16_t value_length = 0;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (!value_length) return BLE_ATT_ERR_UNLIKELY;
        return os_mbuf_append(ctxt->om, value, value_length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t frame[BLE_CONFIG_FRAME_MAX];
        uint16_t length = OS_MBUF_PKTLEN(ctxt->om);
        if (length > sizeof(frame) || length < BLE_CONFIG_HEADER_SIZE) {
            ESP_LOGW(TAG, "[状态] BLE 配置帧长度无效，length=%u", length);
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        if (ble_hs_mbuf_to_flat(ctxt->om, frame, sizeof(frame), NULL) != 0)
            return BLE_ATT_ERR_UNLIKELY;
        if (!ble_config_frame_valid(frame, length)) {
            ESP_LOGW(TAG, "[状态] BLE 配置帧头或声明长度无效，length=%u", length);
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
        ESP_LOGI(TAG, "[状态] 收到 BLE 通用配置，conn=%u function=0x%02X data_length=%u", conn, frame[3], frame[4]);

        switch (frame[3]) {
        case BLE_CONFIG_FUNC_UART: {
            if (frame[4] != BLE_CONFIG_UART_DATA_SIZE) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }

            const uint8_t *data = frame + BLE_CONFIG_HEADER_SIZE;
            // 协议为大端整数 + 三个 CDC 编码字节，不能直接复制到 IDF 的 UART 枚举。
            const uint32_t baud_rate = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                                       ((uint32_t)data[2] << 8) | data[3];
            // 完整保存同一份接收参数，硬件配置交给事件线程，不阻塞 NimBLE 回调。
            system_state_lock();
            system_state_t *state = system_state_get();
            state->baud_rate = baud_rate;
            state->data_bits = data[4];
            state->stop_bits = data[5];
            state->parity = data[6];
            system_state_unlock();
            ESP_LOGI(TAG, "[状态] 收到 UART 参数，baud=%lu data=%u stop_cdc=%u parity_cdc=%u，准备投递应用事件",
                     (unsigned long)baud_rate, data[4], data[5], data[6]);
            if (!data_relay_event_push(TRANSMIT_EVENT_UART_CONFIG_RECEIVED)) {
                return BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            break;
        }
        default:
            break;
        }
        // 未定义功能保持原有帧存取行为；串口命令成功投递后才缓存，硬件校验和应用结果由事件线程记录。
        memcpy(value, frame, length); value_length = length;
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}
