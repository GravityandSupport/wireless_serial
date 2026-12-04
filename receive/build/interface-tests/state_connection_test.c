
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include "wifi_credentials.h"
#define BLE_HS_FOREVER INT32_MAX
#define BLE_HS_EINVAL 3
#define BLE_HS_ENOTSYNCED 22
#define BLE_HS_EBUSY 15
#define BLE_HS_ENOTCONN 7
#define BLE_HS_ENOENT 5
#define BLE_HS_EALREADY 2
#define BLE_HS_EDONE 14
#define BLE_HS_EMSGSIZE 4
#define BLE_HS_ETIMEOUT 13
#define BLE_ADDR_RANDOM_ID 3
#define BLE_HS_CONN_HANDLE_NONE 65535
#define BLE_ERR_REM_USER_CONN_TERM 19
#define BLE_GATT_CHR_PROP_WRITE 8
#define BLE_GAP_EVENT_CONNECT 1
#define BLE_GAP_EVENT_DISCONNECT 2
#define BLE_GAP_EVENT_DISC 3
#define BLE_GAP_EVENT_DISC_COMPLETE 4
#define ESP_LOGW(...) ((void)0)
#define RECEIVER_MAX_SENDERS 32
#define ESP_LOGI(...) ((void)0)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
typedef int portMUX_TYPE;
typedef struct { uint8_t type, val[6]; } ble_addr_t;
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint8_t val[16]; } ble_uuid128_t;
typedef union { ble_uuid_t u; ble_uuid128_t u128; } ble_uuid_any_t;
#define BLE_UUID128_INIT(...) {{128}, {__VA_ARGS__}}
typedef struct { ble_addr_t address; int8_t rssi; char name[32]; int64_t last_seen_ms, last_verified_ms; uint32_t reports; } receiver_sender_t;
typedef void (*receiver_wifi_sent_cb)(const ble_addr_t *, int, void *);
struct ble_npl_event { int unused; };
struct ble_npl_callout { int unused; };
struct ble_gatt_error { int status; };
struct ble_gatt_attr { int unused; };
struct ble_gatt_chr { uint16_t val_handle; uint8_t properties; ble_uuid_any_t uuid; };
struct ble_gatt_svc { uint16_t start_handle, end_handle; ble_uuid_any_t uuid; };
struct ble_gap_event { int type; struct { int status; uint16_t conn_handle; } connect; struct { struct { uint16_t conn_handle; } conn; int reason; } disconnect; struct { int unused; } disc; struct { int reason; } disc_complete; };
typedef int gap_cb(struct ble_gap_event *, void *);
typedef int attr_cb(uint16_t, const struct ble_gatt_error *, struct ble_gatt_attr *, void *);
typedef int mtu_cb(uint16_t, const struct ble_gatt_error *, uint16_t, void *);
typedef int svc_cb(uint16_t, const struct ble_gatt_error *, const struct ble_gatt_svc *, void *);
typedef int chr_cb(uint16_t, const struct ble_gatt_error *, const struct ble_gatt_chr *, void *);
static int connect_count;
static int write_count, write_lengths[4], terminate_rc, cancel_rc, callback_count, callback_status;
static char written[4][65];
static int64_t esp_timer_get_time(void) { return 1000; }
static void *nimble_port_get_dflt_eventq(void) { return NULL; }
static void ble_npl_eventq_put(void *q, struct ble_npl_event *e) { (void)q; (void)e; }
static void ble_npl_callout_stop(struct ble_npl_callout *t) { (void)t; }
static uint32_t ble_npl_time_ms_to_ticks32(uint32_t t) { return t; }
static int ble_npl_callout_reset(struct ble_npl_callout *t, uint32_t ms) { (void)t; (void)ms; return 0; }
static int ble_gap_terminate(uint16_t c, int r) { (void)c; (void)r; return terminate_rc; }
static int ble_gap_conn_cancel(void) { return cancel_rc; }
static int ble_hs_id_infer_auto(int privacy, uint8_t *type) { (void)privacy; *type=0; return 0; }
static int ble_gap_connect(uint8_t type, const ble_addr_t *a, int ms, void *p, gap_cb *cb, void *arg) { (void)type; (void)a; (void)ms; (void)p; (void)cb; (void)arg; ++connect_count; return 0; }
static int ble_uuid_cmp(const ble_uuid_t *a, const ble_uuid_t *b) { return memcmp(a,b,sizeof(ble_uuid128_t)); }
static int ble_gattc_disc_svc_by_uuid(uint16_t c,const ble_uuid_t *u,svc_cb *cb,void *arg) { (void)c; (void)u; (void)cb; (void)arg; return 0; }
static int ble_gattc_disc_all_chrs(uint16_t c,uint16_t a,uint16_t b,chr_cb *cb,void *arg) { (void)c; (void)a; (void)b; (void)cb; (void)arg; return 0; }
static int ble_gattc_exchange_mtu(uint16_t c,mtu_cb *cb,void *arg) { (void)c; (void)cb; (void)arg; return 0; }
static int ble_gattc_write_flat(uint16_t c,uint16_t h,const void *data,uint16_t len,attr_cb *cb,void *arg) {
    (void)c; (void)h; (void)cb; (void)arg;
    assert(write_count<4 && len<=64);
    write_lengths[write_count]=len;
    memcpy(written[write_count++],data,len);
    return 0;
}

struct ble_gap_conn_desc { ble_addr_t peer_ota_addr; };
static ble_addr_t actual_peer;
static bool actual_connected;
static uint16_t actual_mtu;
static int ble_gap_conn_find(uint16_t h, struct ble_gap_conn_desc *d) {
    (void)h; if(!actual_connected) return BLE_HS_ENOTCONN; d->peer_ota_addr=actual_peer; return 0;
}
static uint16_t ble_att_mtu(uint16_t h) { (void)h; return actual_mtu; }
static void inspect_advertisement(const void *d) { (void)d; }
#ifndef RECEIVER_SYSTEM_STATE_H
#define RECEIVER_SYSTEM_STATE_H


#ifdef __cplusplus
extern "C" {
#endif

/* 系统状态的实际对象只在 system_state.c 中以 static 全局变量保存。
 * 今后每新增一个状态字段，必须同时新增该字段的 set/get 接口。
 * ble_mac 同时保留 BLE 地址类型，val[] 使用 NimBLE 的低字节在前顺序。
 */
typedef struct {
    bool ble_connected;
    ble_addr_t ble_mac;
    uint16_t ble_conn_handle;
} system_state_t;

/* 以下接口均加锁并复制数据，不向外暴露静态对象的地址。
 * 设置状态只更新记录，不会实际发起 BLE 连接或断开；正常由 GAP 回调维护。
 */
void system_state_set_ble_connected(bool connected);
bool system_state_get_ble_connected(void);
bool system_state_set_ble_mac(const ble_addr_t *mac);
bool system_state_get_ble_mac(ble_addr_t *mac);
void system_state_set_ble_conn_handle(uint16_t handle);
uint16_t system_state_get_ble_conn_handle(void);

/* 一次读/写连接三项状态，避免其他任务看到部分更新的记录。
 * connected=false 时，MAC 清零、句柄恢复 BLE_HS_CONN_HANDLE_NONE。
 * connected=true 必须提供有效 MAC 和句柄，否则返回 false 且不修改状态。
 */
bool system_state_get_snapshot(system_state_t *state);
bool system_state_set_ble_connection(bool connected, const ble_addr_t *mac, uint16_t handle);

#ifdef __cplusplus
}
#endif
#endif

static system_state_t state = {
    .ble_connected = false,
    .ble_conn_handle = BLE_HS_CONN_HANDLE_NONE,
};
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;

void system_state_set_ble_connected(bool connected)
{
    portENTER_CRITICAL(&state_lock);
    state.ble_connected = connected;
    portEXIT_CRITICAL(&state_lock);
}

bool system_state_get_ble_connected(void)
{
    portENTER_CRITICAL(&state_lock);
    bool connected = state.ble_connected;
    portEXIT_CRITICAL(&state_lock);
    return connected;
}

bool system_state_set_ble_mac(const ble_addr_t *mac)
{
    if (mac == NULL || mac->type > BLE_ADDR_RANDOM_ID) {
        return false;
    }
    portENTER_CRITICAL(&state_lock);
    state.ble_mac = *mac;
    portEXIT_CRITICAL(&state_lock);
    return true;
}

bool system_state_get_ble_mac(ble_addr_t *mac)
{
    if (mac == NULL) {
        return false;
    }
    portENTER_CRITICAL(&state_lock);
    *mac = state.ble_mac;
    portEXIT_CRITICAL(&state_lock);
    return true;
}

void system_state_set_ble_conn_handle(uint16_t handle)
{
    portENTER_CRITICAL(&state_lock);
    state.ble_conn_handle = handle;
    portEXIT_CRITICAL(&state_lock);
}

uint16_t system_state_get_ble_conn_handle(void)
{
    portENTER_CRITICAL(&state_lock);
    uint16_t handle = state.ble_conn_handle;
    portEXIT_CRITICAL(&state_lock);
    return handle;
}

bool system_state_get_snapshot(system_state_t *out)
{
    if (out == NULL) {
        return false;
    }
    portENTER_CRITICAL(&state_lock);
    *out = state;
    portEXIT_CRITICAL(&state_lock);
    return true;
}

bool system_state_set_ble_connection(bool connected, const ble_addr_t *mac, uint16_t handle)
{
    if (connected && (mac == NULL || mac->type > BLE_ADDR_RANDOM_ID ||
                      handle == BLE_HS_CONN_HANDLE_NONE)) {
        return false;
    }
    portENTER_CRITICAL(&state_lock);
    state.ble_connected = connected;
    if (connected) {
        state.ble_mac = *mac;
        state.ble_conn_handle = handle;
    } else {
        memset(&state.ble_mac, 0, sizeof(state.ble_mac));
        state.ble_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    portEXIT_CRITICAL(&state_lock);
    return true;
}
static const char *TAG = "receiver";
/* 与 transmit/main/gatt_svr.c 保持一致；NimBLE 的 UUID 字节按小端顺序填写。 */
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x81, 0x7d, 0x20, 0xb4, 0x91, 0x63, 0x46, 0xa2,
    0x9e, 0x70, 0xa1, 0x65, 0x01, 0x00, 0x55, 0x57);
static const char target_device_name[] = "esp_t";

static receiver_sender_t senders[RECEIVER_MAX_SENDERS];
static size_t sender_count;
static portMUX_TYPE list_lock = portMUX_INITIALIZER_UNLOCKED;

/* Requests and GAP callbacks are serialized on the NimBLE host task. */
static struct ble_npl_event scan_event;
static bool host_ready;
static bool scan_requested;
static bool scan_running;
static uint32_t scan_duration_ms;

static const ble_uuid128_t wifi_ssid_uuid = BLE_UUID128_INIT(
    0x04, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
    0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t wifi_password_uuid = BLE_UUID128_INIT(
    0x05, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
    0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);

static struct {
    bool busy;
    ble_addr_t address;
} connect_request;
static struct ble_npl_event connect_event;

enum wifi_tx_stage {
    WIFI_TX_IDLE, WIFI_TX_QUEUED, WIFI_TX_SERVICE, WIFI_TX_CHARACTERISTICS,
    WIFI_TX_MTU, WIFI_TX_SSID, WIFI_TX_PASSWORD,
};
/* Transient GATT operation data. The persistent connection lives in system_state. */
static struct {
    bool busy;
    enum wifi_tx_stage stage;
    uint32_t token;
    ble_addr_t address;
    uint16_t connection;
    char ssid[WIFI_CREDENTIAL_SSID_MAX + 1];
    char password[WIFI_CREDENTIAL_PASSWORD_MAX + 1];
    uint16_t service_start, service_end, ssid_handle, password_handle;
    receiver_wifi_sent_cb callback;
    void *arg;
} wifi_tx;
static uint32_t wifi_tx_sequence;
static struct ble_npl_event wifi_tx_event;

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_scan(struct ble_npl_event *event);
static void start_connect(struct ble_npl_event *event);
static void start_wifi_tx(struct ble_npl_event *event);

#define PEER_ADDR_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define PEER_ADDR_ARGS(addr) (addr)->val[5], (addr)->val[4], (addr)->val[3], \
                             (addr)->val[2], (addr)->val[1], (addr)->val[0]

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool same_address(const ble_addr_t *a, const ble_addr_t *b)
{
    return a->type == b->type && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

const receiver_sender_t *receiver_find_sender(const ble_addr_t *address)
{
    if (address == NULL) {
        return NULL;
    }

    const receiver_sender_t *sender = NULL;
    portENTER_CRITICAL(&list_lock);
    for (size_t i = 0; i < sender_count; ++i) {
        if (same_address(&senders[i].address, address)) {
            sender = &senders[i];
            break;
        }
    }
    portEXIT_CRITICAL(&list_lock);
    return sender;
}

/* 仅在复制列表时持锁，调用者拿到快照后可在其他任务中安全处理。 */
size_t receiver_senders_snapshot(receiver_sender_t *out, size_t capacity)
{
    if (out == NULL || capacity == 0) {
        return 0;
    }
    portENTER_CRITICAL(&list_lock);
    size_t count = sender_count < capacity ? sender_count : capacity;
    memcpy(out, senders, count * sizeof(*out));
    portEXIT_CRITICAL(&list_lock);
    return count;
}

int receiver_scan_once(uint32_t duration_ms)
{
    if (duration_ms == 0 || duration_ms >= BLE_HS_FOREVER) {
        return BLE_HS_EINVAL;
    }
    int rc = 0;
    portENTER_CRITICAL(&list_lock);
    if (!host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (scan_requested || scan_running || connect_request.busy || wifi_tx.busy) {
        rc = BLE_HS_EBUSY;
    } else {
        scan_duration_ms = duration_ms;
        scan_requested = true;
    }
    portEXIT_CRITICAL(&list_lock);
    if (rc == 0) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &scan_event);
    }
    return rc;
}

int receiver_connect_device(const ble_addr_t *address)
{
    if (address == NULL || address->type > BLE_ADDR_RANDOM_ID) {
        return BLE_HS_EINVAL;
    }
    int rc = 0;
    portENTER_CRITICAL(&list_lock);
    if (!host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (scan_requested || scan_running || connect_request.busy || wifi_tx.busy) {
        rc = BLE_HS_EBUSY;
    } else if (system_state_get_ble_connected()) {
        rc = BLE_HS_EALREADY;
    } else {
        connect_request.address = *address;
        connect_request.busy = true;
    }
    portEXIT_CRITICAL(&list_lock);
    if (rc == 0) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &connect_event);
    }
    return rc;
}

static void start_connect(struct ble_npl_event *event)
{
    (void)event;
    ble_addr_t address;
    portENTER_CRITICAL(&list_lock);
    if (!host_ready || !connect_request.busy) {
        portEXIT_CRITICAL(&list_lock);
        return;
    }
    address = connect_request.address;
    portEXIT_CRITICAL(&list_lock);

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc == 0) {
        rc = ble_gap_connect(own_addr_type, &address, 5000, NULL, gap_event, NULL);
    }
    if (rc != 0) {
        portENTER_CRITICAL(&list_lock);
        connect_request.busy = false;
        portEXIT_CRITICAL(&list_lock);
        ESP_LOGW(TAG, "Connection start failed; rc=%d", rc);
    }
}

int receiver_send_wifi_credentials(const char *ssid, const char *passwd,
                                   receiver_wifi_sent_cb callback, void *arg)
{
    if (!wifi_credentials_valid(ssid, passwd)) {
        return BLE_HS_EINVAL;
    }
    int rc = 0;
    system_state_t state;
    portENTER_CRITICAL(&list_lock);
    system_state_get_snapshot(&state);
    if (!host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (!state.ble_connected || state.ble_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        rc = BLE_HS_ENOTCONN;
    } else if (scan_requested || scan_running || connect_request.busy || wifi_tx.busy) {
        rc = BLE_HS_EBUSY;
    } else {
        memset(&wifi_tx, 0, sizeof(wifi_tx));
        wifi_tx.busy = true;
        wifi_tx.stage = WIFI_TX_QUEUED;
        if (++wifi_tx_sequence == 0) {
            ++wifi_tx_sequence;
        }
        wifi_tx.token = wifi_tx_sequence;
        /* Bind this request to the connection read from the state table. */
        wifi_tx.connection = state.ble_conn_handle;
        wifi_tx.address = state.ble_mac;
        memcpy(wifi_tx.ssid, ssid, strlen(ssid));
        memcpy(wifi_tx.password, passwd, strlen(passwd));
        wifi_tx.callback = callback;
        wifi_tx.arg = arg;
    }
    portEXIT_CRITICAL(&list_lock);
    if (rc == 0) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &wifi_tx_event);
    }
    return rc;
}

/* Host-task-only GATT callbacks. No connect/disconnect is initiated here. */
static void wifi_tx_complete(int status)
{
    portENTER_CRITICAL(&list_lock);
    if (!wifi_tx.busy) {
        portEXIT_CRITICAL(&list_lock);
        return;
    }
    receiver_wifi_sent_cb callback = wifi_tx.callback;
    void *arg = wifi_tx.arg;
    ble_addr_t address = wifi_tx.address;
    memset(&wifi_tx, 0, sizeof(wifi_tx));
    portEXIT_CRITICAL(&list_lock);
    ESP_LOGI(TAG, "Wi-Fi GATT transfer completed; status=%d", status);
    if (callback != NULL) {
        callback(&address, status, arg);
    }
}

static bool wifi_tx_callback_valid(uint16_t handle, void *arg, enum wifi_tx_stage stage)
{
    return wifi_tx.busy && wifi_tx.stage == stage && wifi_tx.connection == handle &&
           wifi_tx.token == (uint32_t)(uintptr_t)arg;
}

static int wifi_tx_write_done(uint16_t handle, const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    bool ssid_done = wifi_tx_callback_valid(handle, arg, WIFI_TX_SSID);
    if (!ssid_done && !wifi_tx_callback_valid(handle, arg, WIFI_TX_PASSWORD)) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0; /* GAP disconnect clears connection state before notifying the caller. */
    }
    if (error->status != 0 || !ssid_done) {
        wifi_tx_complete(error->status);
        return 0;
    }
    wifi_tx.stage = WIFI_TX_PASSWORD;
    int rc = ble_gattc_write_flat(handle, wifi_tx.password_handle, wifi_tx.password,
                                  (uint16_t)strlen(wifi_tx.password), wifi_tx_write_done, arg);
    if (rc != 0) {
        wifi_tx_complete(rc);
    }
    return 0;
}

static void wifi_tx_write_ssid(uint16_t mtu)
{
    if (mtu < strlen(wifi_tx.ssid) + 3 || mtu < strlen(wifi_tx.password) + 3) {
        wifi_tx_complete(BLE_HS_EMSGSIZE);
        return;
    }
    wifi_tx.stage = WIFI_TX_SSID;
    int rc = ble_gattc_write_flat(wifi_tx.connection, wifi_tx.ssid_handle, wifi_tx.ssid,
                                  (uint16_t)strlen(wifi_tx.ssid), wifi_tx_write_done,
                                  (void *)(uintptr_t)wifi_tx.token);
    if (rc != 0) {
        wifi_tx_complete(rc);
    }
}

static int wifi_tx_mtu_done(uint16_t handle, const struct ble_gatt_error *error,
                            uint16_t mtu, void *arg)
{
    if (!wifi_tx_callback_valid(handle, arg, WIFI_TX_MTU)) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status != 0) {
        wifi_tx_complete(error->status);
    } else {
        wifi_tx_write_ssid(mtu);
    }
    return 0;
}

static int wifi_tx_characteristic(uint16_t handle, const struct ble_gatt_error *error,
                                  const struct ble_gatt_chr *chr, void *arg)
{
    if (!wifi_tx_callback_valid(handle, arg, WIFI_TX_CHARACTERISTICS)) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status == 0) {
        if (chr != NULL && (chr->properties & BLE_GATT_CHR_PROP_WRITE)) {
            if (ble_uuid_cmp(&chr->uuid.u, &wifi_ssid_uuid.u) == 0) {
                wifi_tx.ssid_handle = chr->val_handle;
            } else if (ble_uuid_cmp(&chr->uuid.u, &wifi_password_uuid.u) == 0) {
                wifi_tx.password_handle = chr->val_handle;
            }
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        wifi_tx_complete(error->status);
    } else if (wifi_tx.ssid_handle == 0 || wifi_tx.password_handle == 0) {
        wifi_tx_complete(BLE_HS_ENOENT);
    } else {
        uint16_t mtu = ble_att_mtu(handle);
        if (mtu >= strlen(wifi_tx.ssid) + 3 && mtu >= strlen(wifi_tx.password) + 3) {
            wifi_tx_write_ssid(mtu);
        } else {
            wifi_tx.stage = WIFI_TX_MTU;
            int rc = ble_gattc_exchange_mtu(handle, wifi_tx_mtu_done, arg);
            if (rc == BLE_HS_EALREADY) {
                wifi_tx_write_ssid(ble_att_mtu(handle));
            } else if (rc != 0) {
                wifi_tx_complete(rc);
            }
        }
    }
    return 0;
}

static int wifi_tx_service(uint16_t handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_svc *svc, void *arg)
{
    if (!wifi_tx_callback_valid(handle, arg, WIFI_TX_SERVICE)) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status == 0) {
        if (svc != NULL && wifi_tx.service_start == 0 &&
            ble_uuid_cmp(&svc->uuid.u, &service_uuid.u) == 0) {
            wifi_tx.service_start = svc->start_handle;
            wifi_tx.service_end = svc->end_handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        wifi_tx_complete(error->status);
    } else if (wifi_tx.service_start == 0) {
        wifi_tx_complete(BLE_HS_ENOENT);
    } else {
        wifi_tx.stage = WIFI_TX_CHARACTERISTICS;
        int rc = ble_gattc_disc_all_chrs(handle, wifi_tx.service_start,
                                        wifi_tx.service_end, wifi_tx_characteristic, arg);
        if (rc != 0) {
            wifi_tx_complete(rc);
        }
    }
    return 0;
}

static void start_wifi_tx(struct ble_npl_event *event)
{
    (void)event;
    if (!wifi_tx.busy || wifi_tx.stage != WIFI_TX_QUEUED) {
        return;
    }
    system_state_t state;
    system_state_get_snapshot(&state);
    /* Recheck after queuing: never send this request to a replacement connection. */
    if (!state.ble_connected || state.ble_conn_handle != wifi_tx.connection ||
        !same_address(&state.ble_mac, &wifi_tx.address)) {
        wifi_tx_complete(BLE_HS_ENOTCONN);
        return;
    }
    struct ble_gap_conn_desc desc;
    int rc = ble_gap_conn_find(state.ble_conn_handle, &desc);
    if (rc != 0 || !same_address(&desc.peer_ota_addr, &state.ble_mac)) {
        wifi_tx_complete(rc != 0 ? rc : BLE_HS_ENOTCONN);
        return;
    }
    wifi_tx.stage = WIFI_TX_SERVICE;
    rc = ble_gattc_disc_svc_by_uuid(state.ble_conn_handle, &service_uuid.u, wifi_tx_service,
                                   (void *)(uintptr_t)wifi_tx.token);
    if (rc != 0) {
        wifi_tx_complete(rc);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        if (event->connect.status == 0) {
            struct ble_gap_conn_desc desc;
            ble_addr_t address = connect_request.address;
            if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
                address = desc.peer_ota_addr;
            }
            system_state_set_ble_connection(true, &address, event->connect.conn_handle);
            ESP_LOGI(TAG, "Connected; peer=" PEER_ADDR_FMT " handle=%u",
                     PEER_ADDR_ARGS(&address), event->connect.conn_handle);
        } else {
            system_state_set_ble_connection(false, NULL, BLE_HS_CONN_HANDLE_NONE);
            ESP_LOGW(TAG, "Connection failed; status=%d", event->connect.status);
        }
        portENTER_CRITICAL(&list_lock);
        connect_request.busy = false;
        portEXIT_CRITICAL(&list_lock);
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        system_state_t state;
        system_state_get_snapshot(&state);
        if (state.ble_connected && state.ble_conn_handle == event->disconnect.conn.conn_handle) {
            system_state_set_ble_connection(false, NULL, BLE_HS_CONN_HANDLE_NONE);
        }
        if (wifi_tx.busy && wifi_tx.connection == event->disconnect.conn.conn_handle) {
            wifi_tx_complete(BLE_HS_ENOTCONN);
        }
        ESP_LOGI(TAG, "Disconnected; handle=%u reason=%d",
                 event->disconnect.conn.conn_handle, event->disconnect.reason);
        break;
    }
    case BLE_GAP_EVENT_DISC:
        inspect_advertisement(&event->disc);
        break;
    case BLE_GAP_EVENT_DISC_COMPLETE: {
        portENTER_CRITICAL(&list_lock);
        scan_running = false;
        size_t count = sender_count;
        portEXIT_CRITICAL(&list_lock);
        ESP_LOGI(TAG, "Scan completed; reason=%d senders=%u",
                 event->disc_complete.reason, (unsigned)count);
        break;
    }
    default:
        break;
    }
    return 0;
}

static void on_reset(int reason)
{
    portENTER_CRITICAL(&list_lock);
    host_ready = false;
    scan_requested = false;
    scan_running = false;
    scan_duration_ms = 0;
    portEXIT_CRITICAL(&list_lock);
    system_state_set_ble_connection(false, NULL, BLE_HS_CONN_HANDLE_NONE);
    portENTER_CRITICAL(&list_lock);
    connect_request.busy = false;
    portEXIT_CRITICAL(&list_lock);
    wifi_tx_complete(BLE_HS_ENOTSYNCED);
    ESP_LOGW(TAG, "Host reset; reason=%d; waiting for sync and manual scan", reason);
}


static void result_cb(const ble_addr_t *a,int status,void *arg) {
    assert(a->val[0]==42); assert(arg==(void *)1);
    callback_count++; callback_status=status;
}
static void setup(void) {
    memset(&wifi_tx,0,sizeof(wifi_tx)); memset(&connect_request,0,sizeof(connect_request));
    system_state_set_ble_connection(false,NULL,BLE_HS_CONN_HANDLE_NONE);
    host_ready=true; scan_requested=false; scan_running=false;
    actual_peer=(ble_addr_t){0,{42}}; actual_connected=false; actual_mtu=256;
    write_count=0; callback_count=0; callback_status=-1; connect_count=0;
    memset(written,0,sizeof(written));
}
static void connected(void) {
    assert(receiver_connect_device(&actual_peer)==0);
    assert(!system_state_get_ble_connected());
    start_connect(NULL); assert(connect_count==1 && write_count==0);
    actual_connected=true;
    struct ble_gap_event e={0}; e.type=BLE_GAP_EVENT_CONNECT; e.connect.conn_handle=7;
    gap_event(&e,NULL);
    system_state_t snapshot; assert(system_state_get_snapshot(&snapshot));
    assert(snapshot.ble_connected && snapshot.ble_conn_handle==7 && snapshot.ble_mac.val[0]==42);
    assert(!connect_request.busy && write_count==0);
}
static void queue(const char *ssid,const char *password) {
    assert(receiver_send_wifi_credentials(ssid,password,result_cb,(void *)1)==0);
    assert(receiver_send_wifi_credentials(ssid,password,NULL,NULL)==BLE_HS_EBUSY);
    assert(receiver_scan_once(5000)==BLE_HS_EBUSY);
    start_wifi_tx(NULL);
    assert(connect_count==1);
}
static void *token(void) { return (void *)(uintptr_t)wifi_tx.token; }
static void discovered(bool both) {
    void *t=token(); struct ble_gatt_error ok={0},done={BLE_HS_EDONE};
    struct ble_gatt_svc svc={1,20,{0}}; svc.uuid.u128=service_uuid;
    wifi_tx_service(7,&ok,&svc,t); wifi_tx_service(7,&done,NULL,t);
    struct ble_gatt_chr chr={10,BLE_GATT_CHR_PROP_WRITE,{0}};
    chr.uuid.u128=wifi_ssid_uuid; wifi_tx_characteristic(7,&ok,&chr,t);
    if (both) { chr.val_handle=11; chr.uuid.u128=wifi_password_uuid; wifi_tx_characteristic(7,&ok,&chr,t); }
    wifi_tx_characteristic(7,&done,NULL,t);
}
static void done(int expected) {
    fprintf(stderr,"done expected=%d actual=%d callbacks=%d busy=%d stage=%d\n",expected,callback_status,callback_count,wifi_tx.busy,wifi_tx.stage);
    assert(!wifi_tx.busy && callback_count==1 && callback_status==expected);
    assert(system_state_get_ble_connected() && system_state_get_ble_conn_handle()==7);
    assert(wifi_tx.password[0]==0 && connect_count==1);
}
int main(void) {
    struct ble_gatt_error ok={0},denied={0x103};
    setup(); assert(!system_state_get_ble_connected());
    assert(system_state_get_ble_conn_handle()==BLE_HS_CONN_HANDLE_NONE);
    system_state_set_ble_connected(true); assert(system_state_get_ble_connected());
    assert(system_state_set_ble_mac(&actual_peer)); ble_addr_t out;
    assert(system_state_get_ble_mac(&out) && out.val[0]==42);
    system_state_set_ble_conn_handle(19); assert(system_state_get_ble_conn_handle()==19);
    assert(!system_state_set_ble_mac(NULL) && !system_state_get_ble_mac(NULL));
    assert(!system_state_get_snapshot(NULL));
    assert(!system_state_set_ble_connection(true,NULL,7));
    setup(); assert(receiver_send_wifi_credentials("ap","12345678",NULL,NULL)==BLE_HS_ENOTCONN);
    assert(connect_count==0 && write_count==0);
    connected(); assert(receiver_connect_device(&actual_peer)==BLE_HS_EALREADY);
    queue("wireless_serial","12345678"); discovered(true); void *t=token();
    assert(write_count==1 && write_lengths[0]==15 && strcmp(written[0],"wireless_serial")==0);
    wifi_tx_write_done(7,&ok,NULL,t); assert(write_count==2 && write_lengths[1]==8);
    wifi_tx_write_done(7,&ok,NULL,t); done(0);
    callback_count=0; write_count=0;
    queue("ap",""); discovered(true); t=token();
    wifi_tx_write_done(7,&ok,NULL,t); assert(write_lengths[1]==0);
    wifi_tx_write_done(7,&ok,NULL,t); done(0);
    setup(); connected(); queue("ap","12345678"); discovered(false); done(BLE_HS_ENOENT);
    setup(); connected(); actual_mtu=23;
    queue("12345678901234567890123456789012","12345678"); discovered(true);
    assert(wifi_tx.stage==WIFI_TX_MTU && write_count==0);
    wifi_tx_mtu_done(7,&ok,23,token()); done(BLE_HS_EMSGSIZE);
    setup(); connected(); queue("ap","12345678"); discovered(true);
    wifi_tx_write_done(7,&denied,NULL,token()); done(0x103); assert(write_count==1);
    setup(); connected(); queue("ap","12345678"); t=token();
    struct ble_gap_event e={0}; e.type=BLE_GAP_EVENT_DISCONNECT; e.disconnect.conn.conn_handle=7;
    actual_connected=false; gap_event(&e,NULL);
    system_state_t snapshot; system_state_get_snapshot(&snapshot);
    assert(!snapshot.ble_connected && snapshot.ble_conn_handle==BLE_HS_CONN_HANDLE_NONE && snapshot.ble_mac.val[0]==0);
    assert(callback_count==1 && callback_status==BLE_HS_ENOTCONN && !wifi_tx.busy);
    /* A new request must ignore old GATT callbacks, even if the handle is reused. */
    actual_connected=true; system_state_set_ble_connection(true,&actual_peer,7);
    callback_count=0; assert(receiver_send_wifi_credentials("ap","12345678",result_cb,(void *)1)==0);
    start_wifi_tx(NULL); discovered(true); assert(wifi_tx.stage==WIFI_TX_SSID);
    wifi_tx_write_done(7,&ok,NULL,t); assert(wifi_tx.stage==WIFI_TX_SSID && callback_count==0);
    on_reset(9); assert(!system_state_get_ble_connected() && callback_status==BLE_HS_ENOTSYNCED);
    setup(); connected();
    assert(receiver_send_wifi_credentials("ap","12345678",result_cb,(void *)1)==0);
    system_state_set_ble_connection(true,&(ble_addr_t){0,{43}},7);
    start_wifi_tx(NULL); done(BLE_HS_ENOTCONN); assert(write_count==0);
    puts("PASS: state accessors, explicit connection, state-based send, retained connection, repeated send, open AP, GATT failures, MTU, disconnect/reset, stale callback and changed-peer guards");
    return 0;
}
