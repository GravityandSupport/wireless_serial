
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
struct ble_gap_event { int type; struct { int status; uint16_t conn_handle; } connect; struct { struct { uint16_t conn_handle; } conn; } disconnect; };
typedef int gap_cb(struct ble_gap_event *, void *);
typedef int attr_cb(uint16_t, const struct ble_gatt_error *, struct ble_gatt_attr *, void *);
typedef int mtu_cb(uint16_t, const struct ble_gatt_error *, uint16_t, void *);
typedef int svc_cb(uint16_t, const struct ble_gatt_error *, const struct ble_gatt_svc *, void *);
typedef int chr_cb(uint16_t, const struct ble_gatt_error *, const struct ble_gatt_chr *, void *);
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
static int ble_gap_connect(uint8_t type, const ble_addr_t *a, int ms, void *p, gap_cb *cb, void *arg) { (void)type; (void)a; (void)ms; (void)p; (void)cb; (void)arg; return 0; }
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

enum provision_stage {
    PROVISION_IDLE, PROVISION_QUEUED, PROVISION_CONNECTING, PROVISION_SERVICE,
    PROVISION_CHARACTERISTICS, PROVISION_MTU, PROVISION_SSID,
    PROVISION_PASSWORD, PROVISION_CLOSING,
};
static struct {
    bool busy; /* Protected by list_lock, as are the queued inputs. */
    enum provision_stage stage;
    ble_addr_t address;
    char ssid[WIFI_CREDENTIAL_SSID_MAX + 1];
    char password[WIFI_CREDENTIAL_PASSWORD_MAX + 1];
    receiver_wifi_sent_cb callback;
    void *arg;
    uint16_t connection;
    uint16_t service_start, service_end, ssid_handle, password_handle;
    int result;
} provision;
static struct ble_npl_event provision_event;
static struct ble_npl_callout provision_timer;

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_scan(struct ble_npl_event *event);
static void start_provision(struct ble_npl_event *event);
static void provision_timeout(struct ble_npl_event *event);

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
    } else if (scan_requested || scan_running || provision.busy) {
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

int receiver_send_wifi_credentials(const ble_addr_t *address, const char *ssid,
                                   const char *passwd, receiver_wifi_sent_cb callback,
                                   void *arg)
{
    if (address == NULL || address->type > BLE_ADDR_RANDOM_ID ||
        !wifi_credentials_valid(ssid, passwd)) {
        return BLE_HS_EINVAL;
    }
    int rc = 0;
    portENTER_CRITICAL(&list_lock);
    if (!host_ready) {
        rc = BLE_HS_ENOTSYNCED;
    } else if (scan_requested || scan_running || provision.busy) {
        rc = BLE_HS_EBUSY;
    } else {
        memset(&provision, 0, sizeof(provision));
        provision.busy = true;
        provision.stage = PROVISION_QUEUED;
        provision.address = *address;
        memcpy(provision.ssid, ssid, strlen(ssid));
        memcpy(provision.password, passwd, strlen(passwd));
        provision.callback = callback;
        provision.arg = arg;
        provision.connection = BLE_HS_CONN_HANDLE_NONE;
    }
    portEXIT_CRITICAL(&list_lock);
    if (rc == 0) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &provision_event);
    }
    return rc;
}

/* Host-task-only from here through start_provision. Release the reservation
 * only after the connection is gone, so scan/connect procedures cannot overlap.
 */
static void provision_complete(int status)
{
    ble_npl_callout_stop(&provision_timer);
    portENTER_CRITICAL(&list_lock);
    if (!provision.busy) {
        portEXIT_CRITICAL(&list_lock);
        return;
    }
    receiver_wifi_sent_cb callback = provision.callback;
    void *arg = provision.arg;
    ble_addr_t address = provision.address;
    memset(&provision, 0, sizeof(provision));
    portEXIT_CRITICAL(&list_lock);
    ESP_LOGI(TAG, "Wi-Fi GATT transfer completed; status=%d", status);
    if (callback != NULL) {
        callback(&address, status, arg);
    }
}

static void provision_disconnect(void)
{
    if (provision.connection == BLE_HS_CONN_HANDLE_NONE) {
        int rc = ble_gap_conn_cancel();
        if (rc == BLE_HS_ENOENT || rc == BLE_HS_EALREADY) {
            /* NimBLE returns EALREADY when no connection procedure is active. */
            provision_complete(provision.result);
            return;
        }
        if (rc != 0) {
            ble_npl_callout_reset(&provision_timer, ble_npl_time_ms_to_ticks32(200));
        }
        return; /* Successful cancellation is completed by the GAP callback. */
    }
    int rc = ble_gap_terminate(provision.connection, BLE_ERR_REM_USER_CONN_TERM);
    if (rc == BLE_HS_ENOTCONN) {
        provision_complete(provision.result);
    } else if (rc != 0) {
        /* Keep ownership if the controller temporarily rejects termination. */
        ble_npl_callout_reset(&provision_timer, ble_npl_time_ms_to_ticks32(200));
    }
}

static void provision_finish(int status)
{
    if (!provision.busy || provision.stage == PROVISION_CLOSING) {
        return;
    }
    bool connecting = provision.stage == PROVISION_CONNECTING;
    provision.stage = PROVISION_CLOSING;
    provision.result = status;
    memset(provision.ssid, 0, sizeof(provision.ssid));
    memset(provision.password, 0, sizeof(provision.password));
    ble_npl_callout_stop(&provision_timer);
    if (provision.connection != BLE_HS_CONN_HANDLE_NONE) {
        provision_disconnect();
    } else if (connecting) {
        provision_disconnect();
    } else {
        provision_complete(status);
    }
}

static void provision_timeout(struct ble_npl_event *event)
{
    (void)event;
    if (!provision.busy) {
        return;
    }
    if (provision.stage == PROVISION_CLOSING) {
        provision_disconnect();
    } else {
        provision_finish(BLE_HS_ETIMEOUT);
    }
}

static int provision_write_done(uint16_t handle, const struct ble_gatt_error *error,
                                struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    (void)arg;
    if (!provision.busy || handle != provision.connection ||
        (provision.stage != PROVISION_SSID && provision.stage != PROVISION_PASSWORD)) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0; /* Wait for GAP disconnect before releasing this connection. */
    }
    if (error->status != 0 || provision.stage == PROVISION_PASSWORD) {
        provision_finish(error->status);
        return 0;
    }
    provision.stage = PROVISION_PASSWORD;
    int rc = ble_gattc_write_flat(handle, provision.password_handle,
                                  provision.password, strlen(provision.password),
                                  provision_write_done, NULL);
    if (rc != 0) {
        provision_finish(rc);
    }
    return 0;
}

static int provision_mtu_done(uint16_t handle, const struct ble_gatt_error *error,
                              uint16_t mtu, void *arg)
{
    (void)arg;
    if (!provision.busy || handle != provision.connection || provision.stage != PROVISION_MTU) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status != 0) {
        provision_finish(error->status);
        return 0;
    }
    if (mtu < strlen(provision.ssid) + 3 || mtu < strlen(provision.password) + 3) {
        provision_finish(BLE_HS_EMSGSIZE);
        return 0;
    }
    provision.stage = PROVISION_SSID;
    int rc = ble_gattc_write_flat(handle, provision.ssid_handle,
                                  provision.ssid, strlen(provision.ssid),
                                  provision_write_done, NULL);
    if (rc != 0) {
        provision_finish(rc);
    }
    return 0;
}

static int provision_characteristic(uint16_t handle, const struct ble_gatt_error *error,
                                    const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (!provision.busy || handle != provision.connection ||
        provision.stage != PROVISION_CHARACTERISTICS) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status == 0) {
        if (chr != NULL && (chr->properties & BLE_GATT_CHR_PROP_WRITE)) {
            if (ble_uuid_cmp(&chr->uuid.u, &wifi_ssid_uuid.u) == 0) {
                provision.ssid_handle = chr->val_handle;
            } else if (ble_uuid_cmp(&chr->uuid.u, &wifi_password_uuid.u) == 0) {
                provision.password_handle = chr->val_handle;
            }
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        provision_finish(error->status);
    } else if (provision.ssid_handle == 0 || provision.password_handle == 0) {
        provision_finish(BLE_HS_ENOENT);
    } else {
        provision.stage = PROVISION_MTU;
        int rc = ble_gattc_exchange_mtu(handle, provision_mtu_done, NULL);
        if (rc != 0) {
            provision_finish(rc);
        }
    }
    return 0;
}

static int provision_service(uint16_t handle, const struct ble_gatt_error *error,
                             const struct ble_gatt_svc *svc, void *arg)
{
    (void)arg;
    if (!provision.busy || handle != provision.connection || provision.stage != PROVISION_SERVICE) {
        return 0;
    }
    if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    if (error->status == 0) {
        if (svc != NULL && provision.service_start == 0 &&
            ble_uuid_cmp(&svc->uuid.u, &service_uuid.u) == 0) {
            provision.service_start = svc->start_handle;
            provision.service_end = svc->end_handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        provision_finish(error->status);
    } else if (provision.service_start == 0) {
        provision_finish(BLE_HS_ENOENT);
    } else {
        provision.stage = PROVISION_CHARACTERISTICS;
        int rc = ble_gattc_disc_all_chrs(handle, provision.service_start,
                                        provision.service_end, provision_characteristic, NULL);
        if (rc != 0) {
            provision_finish(rc);
        }
    }
    return 0;
}

static int provision_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (!provision.busy) {
        return 0;
    }
    if (event->type == BLE_GAP_EVENT_CONNECT) {
        if (event->connect.status != 0) {
            int status = provision.stage == PROVISION_CLOSING ? provision.result : event->connect.status;
            provision_complete(status);
        } else {
            provision.connection = event->connect.conn_handle;
            if (provision.stage == PROVISION_CLOSING) {
                provision_disconnect();
                return 0;
            }
            provision.stage = PROVISION_SERVICE;
            int rc = ble_gattc_disc_svc_by_uuid(provision.connection, &service_uuid.u,
                                               provision_service, NULL);
            if (rc != 0) {
                provision_finish(rc);
            }
        }
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT &&
               event->disconnect.conn.conn_handle == provision.connection) {
        int status = provision.stage == PROVISION_CLOSING ? provision.result : BLE_HS_ENOTCONN;
        provision_complete(status);
    }
    return 0;
}

static void start_provision(struct ble_npl_event *event)
{
    (void)event;
    if (!provision.busy || provision.stage != PROVISION_QUEUED) {
        return;
    }
    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        provision_finish(rc);
        return;
    }
    provision.stage = PROVISION_CONNECTING;
    ble_npl_callout_reset(&provision_timer, ble_npl_time_ms_to_ticks32(30000));
    rc = ble_gap_connect(own_addr_type, &provision.address, 5000, NULL,
                          provision_gap_event, NULL);
    if (rc != 0) {
        /* No connection procedure exists if initiation failed synchronously. */
        provision_complete(rc);
    }
}


static void result_cb(const ble_addr_t *a, int status, void *arg) {
    assert(a->val[0]==42); assert(arg==(void *)1);
    callback_count++; callback_status=status;
}
static void setup(void) {
    memset(&provision,0,sizeof(provision));
    host_ready=true; scan_requested=false; scan_running=false;
    write_count=0; callback_count=0; callback_status=-1; terminate_rc=0; cancel_rc=0;
    memset(written,0,sizeof(written));
}
static void queue(const char *ssid,const char *password) {
    ble_addr_t a={0,{42}};
    assert(receiver_send_wifi_credentials(&a,ssid,password,result_cb,(void *)1)==0);
    assert(receiver_scan_once(5000)==BLE_HS_EBUSY);
    assert(receiver_send_wifi_credentials(&a,ssid,password,NULL,NULL)==BLE_HS_EBUSY);
    start_provision(NULL);
}
static void connected(void) {
    struct ble_gap_event e={0}; e.type=BLE_GAP_EVENT_CONNECT; e.connect.conn_handle=7;
    provision_gap_event(&e,NULL);
}
static void discovered(bool both) {
    struct ble_gatt_error ok={0},done={BLE_HS_EDONE};
    struct ble_gatt_svc svc={1,20,{0}}; svc.uuid.u128=service_uuid;
    provision_service(7,&ok,&svc,NULL); provision_service(7,&done,NULL,NULL);
    struct ble_gatt_chr chr={10,BLE_GATT_CHR_PROP_WRITE,{0}};
    chr.uuid.u128=wifi_ssid_uuid; provision_characteristic(7,&ok,&chr,NULL);
    if (both) { chr.val_handle=11; chr.uuid.u128=wifi_password_uuid; provision_characteristic(7,&ok,&chr,NULL); }
    provision_characteristic(7,&done,NULL,NULL);
}
static void disconnected(int expected) {
    struct ble_gap_event e={0}; e.type=BLE_GAP_EVENT_DISCONNECT; e.disconnect.conn.conn_handle=7;
    assert(provision.busy && callback_count==0);
    provision_gap_event(&e,NULL);
    assert(!provision.busy && callback_count==1 && callback_status==expected);
    provision_gap_event(&e,NULL); assert(callback_count==1);
}
int main(void) {
    struct ble_gatt_error ok={0},denied={0x103};
    setup(); queue("wireless_serial","12345678"); connected(); discovered(true);
    provision_mtu_done(7,&ok,256,NULL);
    assert(write_count==1 && write_lengths[0]==15 && strcmp(written[0],"wireless_serial")==0);
    provision_write_done(7,&ok,NULL,NULL);
    assert(write_count==2 && write_lengths[1]==8 && strcmp(written[1],"12345678")==0);
    provision_write_done(7,&ok,NULL,NULL); disconnected(0);
    setup(); queue("ap",""); connected(); discovered(true); provision_mtu_done(7,&ok,256,NULL);
    provision_write_done(7,&ok,NULL,NULL); assert(write_count==2 && write_lengths[1]==0);
    provision_write_done(7,&ok,NULL,NULL); disconnected(0);
    setup(); queue("ap","12345678"); connected(); discovered(false); disconnected(BLE_HS_ENOENT);
    setup(); queue("12345678901234567890123456789012","12345678"); connected(); discovered(true);
    provision_mtu_done(7,&ok,23,NULL); assert(write_count==0); disconnected(BLE_HS_EMSGSIZE);
    setup(); queue("ap","12345678"); connected(); discovered(true); provision_mtu_done(7,&ok,256,NULL);
    provision_write_done(7,&denied,NULL,NULL); assert(write_count==1); disconnected(0x103);
    setup(); queue("ap","12345678"); provision_timeout(NULL); assert(provision.busy);
    struct ble_gap_event e={0}; e.type=BLE_GAP_EVENT_CONNECT; e.connect.status=9;
    provision_gap_event(&e,NULL); assert(!provision.busy && callback_count==1 && callback_status==BLE_HS_ETIMEOUT);
    setup(); queue("ap","12345678"); connected(); discovered(true); provision_mtu_done(7,&ok,256,NULL);
    provision_write_done(7,&ok,NULL,NULL); terminate_rc=BLE_HS_EBUSY;
    provision_write_done(7,&ok,NULL,NULL); assert(provision.busy && callback_count==0);
    terminate_rc=0; provision_timeout(NULL); disconnected(0);
    setup(); queue("ap","12345678"); connected(); provision_timeout(NULL); disconnected(BLE_HS_ETIMEOUT);
    setup(); host_ready=false; ble_addr_t a={0,{42}};
    assert(receiver_send_wifi_credentials(&a,"ap","12345678",NULL,NULL)==BLE_HS_ENOTSYNCED);
    host_ready=true; scan_running=true;
    assert(receiver_send_wifi_credentials(&a,"ap","12345678",NULL,NULL)==BLE_HS_EBUSY);
    assert(receiver_send_wifi_credentials(&a,"ap","short",NULL,NULL)==BLE_HS_EINVAL);
    puts("PASS: BLE success, open AP, missing characteristic, short MTU, ATT rejection, connect timeout, disconnect retry, GATT timeout, busy and sync guards");
    return 0;
}
