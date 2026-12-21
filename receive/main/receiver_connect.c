#include "receiver_connect.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "system_state.h"
#include "esp_log.h"
#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "receiver_events.h"
#include "receiver_usb.h"
#include "host/ble_att.h"
#include "receiver_config.h"
#include "data_relay.h"

static const char *TAG = "receiver_connect";
/* 有界等待旧链路回调，超时保留旧状态，不能带着旧链路继续发起连接。 */
#define BLE_DISCONNECT_WAIT_MS 5000U
/* 与 transmit/main/gatt_svr.c 的 gatt_svr_svc_uuid 保持一致。 */
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x81, 0x7d, 0x20, 0xb4, 0x91, 0x63, 0x46, 0xa2,
    0x9e, 0x70, 0xa1, 0x65, 0x01, 0x00, 0x55, 0x57);
/* 顺序：MAC、设备类型、IPv4、端口、SSID、密码、通用配置。 */
static const ble_uuid128_t characteristic_uuids[] = {
    BLE_UUID128_INIT(0x00, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_UUID128_INIT(0x01, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_UUID128_INIT(0x02, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_UUID128_INIT(0x03, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_UUID128_INIT(0x04, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_UUID128_INIT(0x05, 0, 0, 0, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33),
    BLE_CONFIG_UUID_INIT,
};

/* 复用连接状态上报，调用前必须释放系统状态锁；提交失败只记录日志。 */
void send_connection_status(uint8_t status)
{
    receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_CONNECT_RESULT, &status, 1);
}

/*
error->status == 0 且 dsc != NULL：发现一个描述符
    dsc->handle：描述符句柄
    dsc->uuid：描述符 UUID
error->status == BLE_HS_EDONE：指定范围内的描述符发现已完成
*/
static int config_descriptor_found(uint16_t handle, const struct ble_gatt_error *error,
                                   uint16_t value_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (error->status == 0) {
        if (dsc && value_handle == state->ble_config_handle &&
            ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16)
            state->ble_config_cccd_handle = dsc->handle;
        system_state_unlock();
        return 0;
    }
    uint16_t cccd = state->ble_config_cccd_handle;
    system_state_unlock();
    int status = error->status;
    if (status != BLE_HS_EDONE || cccd == 0) {
        send_connection_status(RECEIVER_HID_CONNECT_MISMATCH); // 不匹配，主动断开
        int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (terminate_rc != 0) {
            ESP_LOGW(TAG, "请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
        }
    } else {
        /* 主机回调只投递事件；阻塞等待写入确认必须交给独立事件线程，避免阻塞回调。 */
        if (!data_relay_event_push(RECEIVER_EVENT_WRITE_CCCD)) {
            ESP_LOGW(TAG, "CCCD write event enqueue failed");
            send_connection_status(RECEIVER_HID_CONNECT_FAILED);
            int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            if (terminate_rc != 0) {
                ESP_LOGW(TAG, "CCCD 事件入队失败后请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
            }
        }
    }
    return 0;
}

/*
error->status == 0 且 chr != NULL：发现一个特征值
    chr->val_handle：特征值（Characteristic Value）的句柄
    chr->properties：特征值属性位掩码（如 BLE_GATT_CHR_F_READ、BLE_GATT_CHR_F_WRITE、BLE_GATT_CHR_F_WRITE_NO_RSP、BLE_GATT_CHR_F_NOTIFY、BLE_GATT_CHR_F_INDICATE）
error->status == BLE_HS_EDONE： [start_handle, end_handle] 范围内的特征值发现已全部完成
*/
static int characteristic_found(uint16_t handle, const struct ble_gatt_error *error,
                                const struct ble_gatt_chr *chr, void *arg)
{
    system_state_t *state = system_state_get();
    uint16_t *handles[] = {
        &state->ble_mac_handle, &state->ble_device_type_handle,
        &state->ble_ipv4_handle, &state->ble_port_handle,
        &state->ble_wifi_ssid_handle, &state->ble_wifi_password_handle,
        &state->ble_config_handle,
    };
    /* 既验证 UUID，也验证发送端声明的读写能力。 */
    const uint8_t properties[] = {
        BLE_GATT_CHR_PROP_READ, BLE_GATT_CHR_PROP_READ,
        BLE_GATT_CHR_PROP_READ | BLE_GATT_CHR_PROP_WRITE,
        BLE_GATT_CHR_PROP_READ | BLE_GATT_CHR_PROP_WRITE,
        BLE_GATT_CHR_PROP_WRITE, BLE_GATT_CHR_PROP_WRITE,
        BLE_GATT_CHR_PROP_READ | BLE_GATT_CHR_PROP_WRITE | BLE_GATT_CHR_PROP_INDICATE,
    };
    if (error->status == 0) {
        if (chr != NULL) {
            for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i) {
                if (ble_uuid_cmp(&chr->uuid.u, &characteristic_uuids[i].u) == 0 
                                    && (chr->properties & properties[i]) == properties[i]) {
                    *handles[i] = chr->val_handle;
                    break;
                }
            }
        }
        return 0;
    }
    int status = 0;
    for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i) {
        if (*handles[i] == 0) {
            status = BLE_HS_ENOENT;
            break;
        }
    }    
    if (error->status != BLE_HS_EDONE || status != 0){
        ESP_LOGW(TAG, "Some characteristics not found; status=%d", status);
        send_connection_status(RECEIVER_HID_CONNECT_MISMATCH); // 不匹配，主动断开
        int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (terminate_rc != 0) {
            ESP_LOGW(TAG, "请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
        }
    } else { // 特征发现完毕
        ESP_LOGI(TAG, "All seven characteristics discovered");
        system_state_lock();
        uint16_t value_handle = system_state_get()->ble_config_handle;
        uint16_t end_handle = system_state_get()->ble_service_end_handle;
        system_state_unlock();
        /* 通用配置位于服务最后；实际发现 CCCD，不依赖描述符与值句柄的相对偏移。 */
        int rc = ble_gattc_disc_all_dscs(handle, value_handle, end_handle, config_descriptor_found, arg);
        if (rc != 0){
            send_connection_status(RECEIVER_HID_CONNECT_MISMATCH); // 不匹配，主动断开
            int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            if (terminate_rc != 0) {
                ESP_LOGW(TAG, "请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
            }
        }
    }
    return 0;
}

// error->status == 0 且 svc != NULL：找到一个匹配的服务，此时 svc->start_handle 和 svc->end_handle 即为该服务的属性句柄范围
// error->status == BLE_HS_EDONE：该 UUID 对应的服务发现流程已全部完成（注意：BLE_HS_EDONE 表示正常结束
static int service_found(uint16_t handle, const struct ble_gatt_error *error,
                         const struct ble_gatt_svc *svc, void *arg)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (error->status == 0){
        if(svc != NULL  && ble_uuid_cmp(&svc->uuid.u, &service_uuid.u) == 0) {
            state->ble_service_start_handle = svc->start_handle;
            state->ble_service_end_handle = svc->end_handle;
        }
        system_state_unlock();
        return 0;
    } 
    // 这里表示收到 error->status == BLE_HS_EDONE
    uint16_t start = state->ble_service_start_handle;
    uint16_t end = state->ble_service_end_handle;
    system_state_unlock();
    if (error->status != BLE_HS_EDONE || start == 0) {
        /* 服务发现已完成但没有目标 UUID，属于设备不匹配；由断开回调清理状态。 */
        send_connection_status(RECEIVER_HID_CONNECT_MISMATCH);
        int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (terminate_rc != 0) {
            ESP_LOGW(TAG, "请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
        }
    } else {
        int rc = ble_gattc_disc_all_chrs(handle, start, end, characteristic_found, arg);
        if (rc != 0) {
            send_connection_status(RECEIVER_HID_CONNECT_FAILED); // 特征发现请求失败，主动断开
            int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            if (terminate_rc != 0) {
                ESP_LOGW(TAG, "特征发现请求失败后请求断开 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
            }
        }
    }
    return 0;
}

static int connection_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_NOTIFY_RX) { //收到对端 GATT Server（Peripheral） 发来的 Notification（通知）或 Indication（指示） 时触发
        /* 在回调返回前复制完整 mbuf；队列满或复制失败时丢弃本条，不阻塞主机任务。 */
        if (!data_relay_ble_push(event->notify_rx.om)) {
            ESP_LOGW(TAG, "BLE receive enqueue failed; connection=%u", (unsigned)event->notify_rx.conn_handle);
        }
        return 0;
    }
    if (event->type == BLE_GAP_EVENT_CONNECT) {
        if (event->connect.status != 0) {
            send_connection_status(RECEIVER_HID_CONNECT_FAILED); // 连接失败
            ESP_LOGW(TAG, "BLE connection failed; status=%d", event->connect.status);
        } else {
            /* 先保存实际链路状态，后续发现回调才能验证连接句柄。 */
            system_state_lock();
            system_state_t *state = system_state_get();
            state->ble_conn_handle = event->connect.conn_handle;
            system_state_unlock();
            int rc = ble_gattc_disc_svc_by_uuid(event->connect.conn_handle,
                                               &service_uuid.u, service_found, arg);
            if (rc != 0) {
                send_connection_status(RECEIVER_HID_CONNECT_FAILED); // 服务发现请求失败，主动断开
                int terminate_rc = ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                if (terminate_rc != 0) {
                    ESP_LOGW(TAG, "服务发现请求失败后请求断开 BLE 连接失败; handle=%u rc=%d",
                             (unsigned)event->connect.conn_handle, terminate_rc);
                }
            }
        }
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT) {
        system_state_lock();
        system_state_t *state = system_state_get();
        system_state_clear_ble_handles_locked();
        system_state_unlock();
        receiver_events_uint8_push(RECEIVER_WAIT_EVENT_BLE_DISCONNECTED, 0, BLE_DISCONNECT_WAIT_MS);
        send_connection_status(RECEIVER_HID_CONNECT_DISCONNECTED);
    }
    return 0;
}

int receiver_connect_device(const ble_addr_t *address)
{
    if (address == NULL || address->type > BLE_ADDR_RANDOM_ID) {
        return BLE_HS_EINVAL;
    }

    system_state_lock();
    system_state_t *state = system_state_get();
    uint16_t handle = state->ble_conn_handle;
    system_state_unlock();

    if (handle != BLE_HS_CONN_HANDLE_NONE) {
        uint8_t ignored;
        int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (terminate_rc != 0) {
            ESP_LOGW(TAG, "请求断开当前 BLE 连接失败; handle=%u rc=%d", (unsigned)handle, terminate_rc);
            return terminate_rc;
        }
        /* 等待失败立即退出，保留旧连接状态，避免尚未确认断开就发起新连接。 */
        if (!receiver_events_uint8_pop(RECEIVER_WAIT_EVENT_BLE_DISCONNECTED, &ignored, BLE_DISCONNECT_WAIT_MS)) {
            ESP_LOGW(TAG, "等待 BLE 断开超时; handle=%u", (unsigned)handle);
            return BLE_HS_ETIMEOUT;
        }
    }

    system_state_lock();
    system_state_clear_ble_handles_locked();
    state->ble_mac = *address;
    system_state_unlock();
    
    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        rc = ble_gap_connect(own_addr_type, address, 3000, NULL, connection_gap_event, NULL);
    }
    return rc;
}

void receiver_connect_on_reset(void)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    system_state_clear_ble_handles_locked();
    system_state_unlock();
}
