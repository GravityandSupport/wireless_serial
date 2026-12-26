#include "transmit_config.h"
#include "nimble/nimble_port.h"
#include "lwip/inet.h"
#include "data_relay.h"
#include "transmit_uart.h"
#include "system_state.h"
#include "esp_log.h"
#include <string.h>
#include "../../common/ble_config.h"

/* 校验发送端收到的一份完整 ATT 配置帧；不接受尾部填充或跨 ATT 拼帧。 */
static bool ble_config_frame_valid(const uint8_t *frame, size_t length)
{
    return frame && length >= BLE_CONFIG_HEADER_SIZE &&
           frame[0] == 'B' && frame[1] == 'L' && frame[2] == 'E' &&
           length == BLE_CONFIG_HEADER_SIZE + (size_t)frame[4];
}

/* 端口用 4 字节大端二进制上报，不按主机序或 ASCII 发送。 */
static void ble_config_write_u32(uint8_t data[4], uint32_t number)
{
    data[0] = (uint8_t)(number >> 24);
    data[1] = (uint8_t)(number >> 16);
    data[2] = (uint8_t)(number >> 8);
    data[3] = (uint8_t)number;
}

static struct ble_npl_callout report_callout;
static struct ble_npl_event report_request_event;
/* 下列上报状态只在 NimBLE 主机任务访问，业务事件通过主机队列切入。 */
static bool report_requested;
static bool subscribed, pending;
/* 仅在上帧 indication 获得 ATT 确认后推进；资源不足则后续 callout 重试。 */
static unsigned phase;
static uint32_t reported_ip;
static uint16_t reported_port;
static uint8_t value[BLE_CONFIG_FRAME_MAX];
static uint16_t value_length;

static void report_endpoint(struct ble_npl_event *event)
{
    system_state_lock();
    const uint16_t connection = system_state_get()->ble_conn_handle;
    const uint16_t transmit_config_handle = system_state_get()->ble_config_handle;
    const uint16_t port = system_state_get()->local_port;
    const bool has_ip = system_state_get()->wifi_connected;
    char local_ip[16];
    memcpy(local_ip, system_state_get()->local_ip, sizeof(local_ip));
    system_state_unlock();
    struct in_addr ip = {0};
    const bool network_ready = has_ip && inet_aton(local_ip, &ip) != 0 && ip.s_addr != 0;
    const bool ready = network_ready && port != 0;
    static bool had_network;
    if (!network_ready && had_network) {
        // 断网时也由事件线程先停工作线程、再关闭 socket；队列和预选端口保留。
        if (data_relay_event_push(TRANSMIT_EVENT_START_UDP)) had_network = false;
    } else if (network_ready) {
        had_network = true;
    }
    if (network_ready && subscribed && connection != BLE_HS_CONN_HANDLE_NONE &&
        !report_requested && (phase < 2 || ip.s_addr != reported_ip || port != reported_port)) {
        if (!data_relay_event_push(TRANSMIT_EVENT_SEND_ENDPOINT))
            ESP_LOGW("transmit_config", "Endpoint event queue full");
    }
    if (!pending) {
        if (!ready) {
            phase = 0; reported_ip = 0; reported_port = 0; report_requested = false;
        } else if (ip.s_addr != reported_ip || port != reported_port) {
            /* 对同一快照先上报 IP，再上报端口；地址变化会重新发送两帧。 */
            reported_ip = ip.s_addr; reported_port = port; phase = 0;
        }
        if (report_requested && ready && subscribed && connection != BLE_HS_CONN_HANDLE_NONE && phase < 2) {
            uint8_t data[4];
            uint8_t function;
            if (phase == 0) {
                function = BLE_CONFIG_FUNC_IPV4;
                /* 解析后的地址已为网络序，复制内存即得到四个地址字节。 */
                memcpy(data, &reported_ip, sizeof(data));
            } else {
                function = BLE_CONFIG_FUNC_UDP_PORT;
                ble_config_write_u32(data, reported_port);
            }
            uint8_t frame[BLE_CONFIG_HEADER_SIZE + 4];
            /* 上报固定为 4 字节数据，长度字段不含 5 字节头；直接组装完整 ATT 值。 */
            frame[0] = 'B';
            frame[1] = 'L';
            frame[2] = 'E';
            frame[3] = function;
            frame[4] = sizeof(data);
            memcpy(frame + BLE_CONFIG_HEADER_SIZE, data, sizeof(data));
            const size_t length = sizeof(frame);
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
    if (report_requested && ready && !pending && phase >= 2) {
        // 两帧均已获得 ATT 确认，才进入 UDP 启动；队列满时下轮继续投递。
        if (data_relay_event_push(TRANSMIT_EVENT_START_UDP)) report_requested = false;
    }
    /* 只在端点改变/重订阅时触发业务事件，不周期重复发送已确认的端点。 */
    ble_npl_callout_reset(&report_callout, ble_npl_time_ms_to_ticks32(200));
}

static void request_endpoint(struct ble_npl_event *event)
{
    (void)event;
    if (!report_requested) {
        reported_ip = 0;
        reported_port = 0;
        phase = 0;
        report_requested = true;
    }
}

void transmit_config_send_endpoint(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &report_request_event);
}

void transmit_config_init(void)
{
    ble_npl_event_init(&report_request_event, request_endpoint, NULL);
    ble_npl_callout_init(&report_callout, nimble_port_get_dflt_eventq(), report_endpoint, NULL);
    ble_npl_callout_reset(&report_callout, ble_npl_time_ms_to_ticks32(200));
}

void transmit_config_gap_event(struct ble_gap_event *event)
{
    system_state_lock();
    const uint16_t connection = system_state_get()->ble_conn_handle;
    const uint16_t transmit_config_handle = system_state_get()->ble_config_handle;
    system_state_unlock();
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: // 蓝牙连接成功
        if (event->connect.status == 0) {
            system_state_lock();
            system_state_get()->ble_conn_handle = event->connect.conn_handle;
            system_state_unlock();
            subscribed = false; pending = false; phase = 0; report_requested = false;
            value_length = 0;
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        system_state_lock();
        system_state_get()->ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        system_state_unlock();
        subscribed = false; pending = false; phase = 0; value_length = 0; report_requested = false;
        break;
    case BLE_GAP_EVENT_SUBSCRIBE: // 中心设备向外围设备写入CCCD描述符的值触发事件
        if (event->subscribe.conn_handle == connection &&
            event->subscribe.attr_handle == transmit_config_handle) {
            subscribed = event->subscribe.cur_indicate;
            if (subscribed && !event->subscribe.prev_indicate) {
                reported_ip = 0; reported_port = 0;
            }
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_TX: //外围设备（Peripheral）刚刚完成了一次通知（Notification）或指示（Indication）的发送尝试，或者一次指示事务已经完结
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
        switch (frame[3]) {
        case BLE_CONFIG_FUNC_UART: {
            if (frame[4] != BLE_CONFIG_UART_DATA_SIZE) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            const uint8_t *data = frame + BLE_CONFIG_HEADER_SIZE;
            // 协议为大端整数 + 三个 CDC 编码字节，不能直接复制到 IDF 的 UART 枚举。
            const uint32_t baud_rate = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                                       ((uint32_t)data[2] << 8) | data[3];
            const esp_err_t err = transmit_uart_request_config(baud_rate, data[4], data[5], data[6]);
            if (err != ESP_OK) {
                ESP_LOGW("transmit_config", "UART configuration rejected: %s", esp_err_to_name(err));
                if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NOT_SUPPORTED) {
                    return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
                }
                return err == ESP_ERR_TIMEOUT || err == ESP_ERR_NO_MEM
                           ? BLE_ATT_ERR_INSUFFICIENT_RES : BLE_ATT_ERR_UNLIKELY;
            }
            break;
        }
        default:
            break;
        }
        // 未定义功能保持原有帧存取行为；串口命令仅在校验并成功入队后保存，不在 BLE 回调等待硬件。
        memcpy(value, frame, length); value_length = length;
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}
