#include "receiver_send.h"
#include <stddef.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include "esp_timer.h"
#include "system_state.h"
#include "esp_log.h"
#include "host/ble_att.h"
#include "host/ble_hs.h"

static const char *TAG = "receiver_send";
static pthread_mutex_t send_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t send_cond = PTHREAD_COND_INITIALIZER;

static void send_completed(receiver_ble_send_context_t *context, int status)
{
    if (context != NULL) {
        pthread_mutex_lock(&send_mutex);
        context->status = status;
        context->completed = true;
        pthread_cond_broadcast(&send_cond);
        pthread_mutex_unlock(&send_mutex);
    }
}

int receiver_ble_send_wait(receiver_ble_send_context_t *context, uint32_t timeout_ms)
{
    if (context == NULL || timeout_ms > INT32_MAX - 1000U) {
        return BLE_HS_EINVAL;
    }
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        return BLE_HS_EOS;
    }
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&send_mutex);
    while (!context->completed) {
        int error = pthread_cond_timedwait(&send_cond, &send_mutex, &deadline);
        /* 其他消息完成或虚假唤醒时，继续检查当前消息。 */
        if (error == ETIMEDOUT) {
            pthread_mutex_unlock(&send_mutex);
            return BLE_HS_ETIMEOUT;
        } else if (error != 0) {
            pthread_mutex_unlock(&send_mutex);
            return BLE_HS_EOS;
        }
    }
    pthread_mutex_unlock(&send_mutex);
    return 0;
}

static int write_complete(uint16_t connection, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr, void *arg)
{
    receiver_ble_send_context_t *context = arg;
    int status = error->status;
    if (status != 0) {
        ESP_LOGW(TAG, "GATT write failed; connection=%u attribute=%u status=%d",
                 connection, error->att_handle, status);
    } else {
        ESP_LOGI(TAG, "GATT write completed; connection=%u attribute=%u",
                 connection, attr != NULL ? attr->handle : 0);
    }
    /* 最后一次访问结构体；唤醒后等待任务即可安全返回或复用变量。 */
    send_completed(context, status);
    return 0;
}

static int submit_write(uint16_t value_handle, const void *data, uint16_t length,
                        ble_gatt_attr_fn *callback, void *arg)
{
    if (value_handle == 0 || (data == NULL && length != 0)) {
        return BLE_HS_EINVAL;
    }

    system_state_lock();
    const system_state_t *state = system_state_get();
    uint16_t connection = state->ble_conn_handle;
    int rc = 0;
    if (!state->ble_host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (!state->ble_connected || connection == BLE_HS_CONN_HANDLE_NONE) {
        rc = BLE_HS_ENOTCONN;
    } else if (state->ble_connecting) {
        rc = BLE_HS_EBUSY;
    } else if (!state->ble_gatt_ready) {
        rc = BLE_HS_ENOENT;
    } else if (value_handle != state->ble_ipv4_handle &&
               value_handle != state->ble_port_handle &&
               value_handle != state->ble_wifi_ssid_handle &&
               value_handle != state->ble_wifi_password_handle &&
               value_handle != state->ble_config_handle) {
        rc = BLE_HS_ENOENT;
    }
    system_state_unlock();
    if (rc != 0) {
        return rc;
    }

    /* 普通 Write Request 不自动拆分；长数据需另行设计长写入接口。 */
    uint16_t mtu = ble_att_mtu(connection);
    if (mtu == 0) {
        return BLE_HS_ENOTCONN;
    }
    if (mtu < 3 || length > mtu - 3 || length > 512) {
        return BLE_HS_EMSGSIZE;
    }

    /* 空数据使用有效地址传入底层，长度仍为 0，可用于发送空 Wi-Fi 密码。 */
    static const uint8_t empty_data;
    return ble_gattc_write_flat(connection, value_handle,
                                data != NULL ? data : &empty_data, length,
                                callback, arg);
}

int receiver_ble_send(uint16_t value_handle, const void *data, uint16_t length, receiver_ble_send_context_t *arg)
{
    if (arg != NULL) {
        pthread_mutex_lock(&send_mutex);
        arg->completed = false;
        arg->status = 0;
        pthread_mutex_unlock(&send_mutex);
    }
    int rc = submit_write(value_handle, data, length, write_complete, arg);
    if (rc != 0) {
        send_completed(arg, rc);
    }
    return rc;
}
