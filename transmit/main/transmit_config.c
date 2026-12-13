#include "transmit_config.h"
#include "nimble/nimble_port.h"
#include "wifi_station.h"
#include "udp_sender.h"
#include "esp_log.h"

uint16_t transmit_config_handle;
static struct ble_npl_callout report_callout;
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
static bool subscribed, pending;
/* 仅在上帧 indication 获得 ATT 确认后推进；资源不足则后续 callout 重试。 */
static unsigned phase;
static uint32_t reported_ip;
static uint16_t reported_port;
static uint8_t value[BLE_CONFIG_FRAME_MAX];
static uint16_t value_length;

static void report_endpoint(struct ble_npl_event *event)
{
    receiver_wifi_status_t wifi;
    uint16_t port = udp_sender_local_port();
    bool ready = receiver_wifi_get_status(&wifi) == ESP_OK && wifi.has_ip && port != 0;
    if (!pending) {
        if (!ready) {
            phase = 0; reported_ip = 0; reported_port = 0;
        } else if (wifi.ip.addr != reported_ip || port != reported_port) {
            /* 对同一快照先上报 IP，再上报端口；地址变化会重新发送两帧。 */
            reported_ip = wifi.ip.addr; reported_port = port; phase = 0;
        }
        if (ready && subscribed && connection != BLE_HS_CONN_HANDLE_NONE && phase < 2) {
            uint8_t data[4];
            uint8_t function;
            if (phase == 0) {
                function = BLE_CONFIG_FUNC_IPV4;
                /* esp_ip4_addr_t.addr 已为网络序，复制内存即得到四个地址字节。 */
                memcpy(data, &reported_ip, sizeof(data));
            } else {
                function = BLE_CONFIG_FUNC_UDP_PORT;
                ble_config_write_u32(data, reported_port);
            }
            uint8_t frame[BLE_CONFIG_HEADER_SIZE + 4];
            size_t length = ble_config_build(frame, function, data, sizeof(data));
            struct os_mbuf *om = ble_hs_mbuf_from_flat(frame, length);
            if (om) {
                /* 先置 pending，兼容协议栈同步发出发送事件；API 总会消费 om。 */
                pending = true;
                int rc = ble_gatts_indicate_custom(connection, transmit_config_handle, om);
                if (rc != 0) {
                    pending = false;
                } else {
                    memcpy(value, frame, length); value_length = length;
                }
            }
        }
    }
    /* 定期核对 Wi-Fi 和实际监听端口；只在端点改变/重订阅时发帧，无周期重复上报。 */
    ble_npl_callout_reset(&report_callout, ble_npl_time_ms_to_ticks32(200));
}

void transmit_config_init(void)
{
    ble_npl_callout_init(&report_callout, nimble_port_get_dflt_eventq(), report_endpoint, NULL);
    ble_npl_callout_reset(&report_callout, ble_npl_time_ms_to_ticks32(200));
}

void transmit_config_gap_event(struct ble_gap_event *event)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            connection = event->connect.conn_handle;
            subscribed = false; pending = false; phase = 0;
            value_length = 0;
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        if (event->disconnect.conn.conn_handle == connection) {
            connection = BLE_HS_CONN_HANDLE_NONE;
            subscribed = false; pending = false; phase = 0; value_length = 0;
        }
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.conn_handle == connection &&
            event->subscribe.attr_handle == transmit_config_handle) {
            subscribed = event->subscribe.cur_indicate;
            if (subscribed && !event->subscribe.prev_indicate) {
                reported_ip = 0; reported_port = 0;
            }
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_TX:
        if (event->notify_tx.conn_handle == connection &&
            event->notify_tx.attr_handle == transmit_config_handle && event->notify_tx.indication) {
            /* status=0 仅表示提交成功；EDONE 才是对端确认，错误时重发当前帧。 */
            if (event->notify_tx.status == BLE_HS_EDONE) { pending = false; ++phase; }
            else if (event->notify_tx.status != 0) pending = false;
        }
        break;
    default:
        break;
    }
}

int transmit_config_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (!value_length) return BLE_ATT_ERR_UNLIKELY;
        return os_mbuf_append(ctxt->om, value, value_length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t frame[BLE_CONFIG_FRAME_MAX];
        uint16_t length = OS_MBUF_PKTLEN(ctxt->om);
        if (length > sizeof(frame) || length < BLE_CONFIG_HEADER_SIZE)
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (ble_hs_mbuf_to_flat(ctxt->om, frame, sizeof(frame), NULL) != 0)
            return BLE_ATT_ERR_UNLIKELY;
        if (!ble_config_frame_valid(frame, length)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        /* 当前接收方向只提供通用帧存取，不执行尚未启用的波特率配置。
         * 后续功能需在确认协议后增加，不能把任意写入当作 UART 控制命令。 */
        memcpy(value, frame, length); value_length = length;
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}
