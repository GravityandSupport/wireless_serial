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

static const char *TAG = "receiver_connect";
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

static struct ble_npl_event connect_event;
/* 参数在接受请求时复制；token 使重置前的异步回调失效。 */
static struct {
    ble_addr_t address;
} request;

static int connection_gap_event(struct ble_gap_event *event, void *arg);
static void start_connect(struct ble_npl_event *event);

/* 复用连接状态上报，调用前必须释放系统状态锁；提交失败只记录日志。 */
static void send_connection_status(uint8_t status)
{
    esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                        RECEIVER_HID_SUB_BLE_CONNECT_RESULT, &status, 1);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "BLE connection status reply failed; status=%u rc=%s",
                 (unsigned)status, esp_err_to_name(rc));
    }
}

static bool same_address(const ble_addr_t *a, const ble_addr_t *b)
{
    return a->type == b->type && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

/* 以下发现回调都在主机任务执行；持锁检查，防止旧连接结果写入新状态。 */
static bool discovery_valid_locked(uint16_t handle, void *arg)
{
    system_state_t *state = system_state_get();
    return state->ble_connecting && state->ble_connected &&
           state->ble_conn_handle == handle;
}

/* 完成一次请求，回调前释放锁，允许业务读取系统状态。 */
static void finish_request(int status, uint32_t token)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (!state->ble_connecting) {
        system_state_unlock();
        return;
    }
    state->ble_connecting = false;
    state->ble_gatt_ready = status == 0;
    state->ble_connect_status = status;
    if (status != 0) {
        uint16_t handle = state->ble_conn_handle;
        system_state_clear_ble_handles_locked();
        if (state->ble_connected) {
            state->ble_conn_handle = handle;
        }
    }
    system_state_unlock();
    ESP_LOGI(TAG, "Connection and discovery finished; status=%d", status);
    if (status == 0) {
        esp_err_t rc = receiver_events_post(RECEIVER_EVENT_BLE_READY);
        if (rc != ESP_OK) {
            ESP_LOGE(TAG, "Failed to post BLE ready event; rc=%d", rc);
        }
    }
}

/* 只有订阅写入成功才宣布 BLE 就绪，避免 STA 抢先连网导致首轮端点丢失。 */
static void complete_discovery(uint16_t handle, int status, void *arg)
{
    finish_request(status, (uint32_t)(uintptr_t)arg);
    send_connection_status(status == 0 ? RECEIVER_HID_CONNECT_SUCCESS : RECEIVER_HID_CONNECT_MISMATCH);
    if (status != 0) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
}

static int config_subscribed(uint16_t handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg)
{
    system_state_lock();
    bool valid = discovery_valid_locked(handle, arg);
    system_state_unlock();
    if (valid) complete_discovery(handle, error->status, arg);
    return 0;
}

static int config_descriptor_found(uint16_t handle, const struct ble_gatt_error *error,
                                   uint16_t value_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    system_state_lock();
    if (!discovery_valid_locked(handle, arg)) { system_state_unlock(); return 0; }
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
    if (status == BLE_HS_EDONE && cccd != 0) {
        /* CCCD 按 ATT 规范为小端；0x0002 开启 indication。业务端口仍使用大端。 */
        const uint8_t enable[] = {2, 0};
        int rc = ble_gattc_write_flat(handle, cccd, enable, sizeof(enable), config_subscribed, arg);
        if (rc != 0) complete_discovery(handle, rc, arg);
    } else {
        complete_discovery(handle, status == BLE_HS_EDONE ? BLE_HS_ENOENT : status, arg);
    }
    return 0;
}

static int characteristic_found(uint16_t handle, const struct ble_gatt_error *error,
                                const struct ble_gatt_chr *chr, void *arg)
{
    system_state_lock();
    if (!discovery_valid_locked(handle, arg)) {
        system_state_unlock();
        return 0;
    }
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
                if (ble_uuid_cmp(&chr->uuid.u, &characteristic_uuids[i].u) == 0 &&
                    (chr->properties & properties[i]) == properties[i]) {
                    *handles[i] = chr->val_handle;
                    break;
                }
            }
        }
        system_state_unlock();
        return 0;
    }
    int status = error->status;
    if (status == BLE_HS_EDONE) {
        status = 0;
        for (size_t i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i) {
            if (*handles[i] == 0) {
                status = BLE_HS_ENOENT;
                break;
            }
        }
        if (status == 0) {
            ESP_LOGI(TAG, "All seven characteristics discovered");
        } else {
            ESP_LOGW(TAG, "Some characteristics not found; status=%d", status);
        }
    }
    system_state_unlock();
    if (status == 0) {
        system_state_lock();
        uint16_t value_handle = system_state_get()->ble_config_handle;
        uint16_t end_handle = system_state_get()->ble_service_end_handle;
        system_state_unlock();
        /* 通用配置位于服务最后；实际发现 CCCD，不依赖描述符与值句柄的相对偏移。 */
        int rc = ble_gattc_disc_all_dscs(handle, value_handle, end_handle, config_descriptor_found, arg);
        if (rc != 0) complete_discovery(handle, rc, arg);
    } else {
        complete_discovery(handle, status, arg);
    }
    return 0;
}

static int service_found(uint16_t handle, const struct ble_gatt_error *error,
                         const struct ble_gatt_svc *svc, void *arg)
{
    system_state_lock();
    if (!discovery_valid_locked(handle, arg)) {
        system_state_unlock();
        return 0;
    }
    system_state_t *state = system_state_get();
    if (error->status == 0) {
        if (svc != NULL && state->ble_service_start_handle == 0 &&
            ble_uuid_cmp(&svc->uuid.u, &service_uuid.u) == 0) {
            state->ble_service_start_handle = svc->start_handle;
            state->ble_service_end_handle = svc->end_handle;
        }
        system_state_unlock();
        return 0;
    }
    uint16_t start = state->ble_service_start_handle;
    uint16_t end = state->ble_service_end_handle;
    system_state_unlock();
    if (error->status != BLE_HS_EDONE) {
        finish_request(error->status, (uint32_t)(uintptr_t)arg);
    } else if (start == 0) {
        /* 服务不存在时立即结束，不进入任何读写流程。 */
        finish_request(BLE_HS_ENOENT, (uint32_t)(uintptr_t)arg);
    } else {
        int rc = ble_gattc_disc_all_chrs(handle, start, end, characteristic_found, arg);
        if (rc != 0) {
            finish_request(rc, (uint32_t)(uintptr_t)arg);
        }
    }
    return 0;
}

static int connection_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_NOTIFY_RX) {
        system_state_lock();
        const system_state_t *state = system_state_get();
        bool current = state->ble_connected && state->ble_conn_handle == event->notify_rx.conn_handle &&
                       state->ble_config_handle == event->notify_rx.attr_handle;
        system_state_unlock();
        if (current) receiver_config_receive(event->notify_rx.conn_handle, event->notify_rx.om);
        return 0;
    }
    if (event->type == BLE_GAP_EVENT_CONNECT) {
        if (event->connect.status != 0) {
            finish_request(event->connect.status, (uint32_t)(uintptr_t)arg);
            send_connection_status(RECEIVER_HID_CONNECT_FAILED);
        } else {
            /* 先保存实际链路状态，后续发现回调才能验证连接句柄。 */
            system_state_lock();
            system_state_t *state = system_state_get();
            state->ble_connected = true;
            state->ble_conn_handle = event->connect.conn_handle;
            system_state_unlock();
            int rc = ble_gattc_disc_svc_by_uuid(event->connect.conn_handle,
                                               &service_uuid.u, service_found, arg);
            if (rc != 0) {
                finish_request(rc, (uint32_t)(uintptr_t)arg);
            }
        }
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT) {
        uint16_t handle = event->disconnect.conn.conn_handle;
        system_state_lock();
        system_state_t *state = system_state_get();
        bool current = state->ble_connected && state->ble_conn_handle == handle;
        if (current) {
            state->ble_connected = false;
            state->ble_connect_status = BLE_HS_ENOTCONN;
            system_state_clear_ble_handles_locked();
            memset(&state->ble_mac, 0, sizeof(state->ble_mac));
        }
        system_state_unlock();
        if (current) {
            finish_request(BLE_HS_ENOTCONN, (uint32_t)(uintptr_t)arg);
            receiver_events_post(RECEIVER_EVENT_UPDATE_REMOTE_ENDPOINT);
            send_connection_status(RECEIVER_HID_CONNECT_DISCONNECTED);
        }
    }
    return 0;
}

static void start_connect(struct ble_npl_event *event)
{
    (void)event;
    system_state_lock();
    system_state_t *state = system_state_get();
    if (!state->ble_host_ready || !state->ble_connecting || state->ble_connected) {
        system_state_unlock();
        return;
    }
    ble_addr_t address = request.address;
    system_state_unlock();
    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        rc = ble_gap_connect(own_addr_type, &address, 5000, NULL,
                             connection_gap_event, NULL);
    }
    if (rc != 0) {
        finish_request(rc, 0);
    }
}

void receiver_connect_init(void)
{
    ble_npl_event_init(&connect_event, start_connect, NULL);
}

int receiver_connect_device(const ble_addr_t *address)
{
    if (address == NULL || address->type > BLE_ADDR_RANDOM_ID) {
        return BLE_HS_EINVAL;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    int rc = 0;
    if (!state->ble_host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (state->scan_running || state->ble_connecting) {
        rc = BLE_HS_EBUSY;
    } else if (state->ble_connected) {
        uint16_t handle = state->ble_conn_handle;
        /* 不持状态锁调用协议栈或等待，否则 DISCONNECT 回调无法更新 ble_connected。 */
        system_state_unlock();
        int terminate_rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        if (terminate_rc != 0) {
            ESP_LOGW(TAG, "Failed to terminate current BLE connection; rc=%d", terminate_rc);
        }
        system_state_lock();
        state = system_state_get();
        for (int i = 0; i < 10 && state->ble_connected; ++i) {
            system_state_unlock();
            vTaskDelay(pdMS_TO_TICKS(10));
            system_state_lock();
            state = system_state_get();
        }
        if (state->ble_connected) {
            rc = BLE_HS_EALREADY;
        } else if (!state->ble_host_ready) {
            rc = BLE_HS_ENOTSYNCED;
        } else if (state->scan_running || state->ble_connecting) {
            /* 等待期间其他任务可能改变状态，继续连接前必须重新检查。 */
            rc = BLE_HS_EBUSY;
        }
    }
    if (rc == 0) {
        bool found = false;
        for (size_t i = 0; i < state->sender_count; ++i) {
            if (same_address(&state->senders[i].address, address)) {
                found = true;
                break;
            }
        }
        if (!found) {
            rc = BLE_HS_ENOENT;
        }
    }
    if (rc == 0) {
        /* 只有请求通过全部检查后才清空旧句柄。 */
        system_state_clear_ble_handles_locked();
        state->ble_connecting = true;
        state->ble_connect_status = 0;
        state->ble_mac = *address;
        request.address = *address;
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &connect_event);
    }
    system_state_unlock();
    return rc;
}

void receiver_connect_on_reset(void)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    state->ble_connected = false;
    system_state_clear_ble_handles_locked();
    memset(&state->ble_mac, 0, sizeof(state->ble_mac));
    state->ble_connect_status = BLE_HS_ENOTSYNCED;
    system_state_unlock();
    receiver_events_post(RECEIVER_EVENT_UPDATE_REMOTE_ENDPOINT);
    finish_request(BLE_HS_ENOTSYNCED, 0);
}
