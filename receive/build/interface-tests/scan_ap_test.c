
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include "wifi_credentials.h"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_NOT_FOUND 3
#define ESP_ERR_NO_MEM 4
#define WIFI_EVENT 1
#define ESP_EVENT_ANY_ID -1
#define WIFI_EVENT_AP_START 2
#define WIFI_EVENT_AP_STOP 3
#define BIT0 1
#define BIT1 2
#define pdFALSE 0
#define pdPASS 1
#define pdMS_TO_TICKS(x) (x)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
typedef int _lock_t;
static void _lock_acquire(_lock_t *l) { (void)l; }
static void _lock_release(_lock_t *l) { (void)l; }
typedef int esp_event_base_t;
typedef void *esp_event_handler_instance_t;
typedef unsigned EventBits_t;
typedef unsigned *EventGroupHandle_t;
typedef int BaseType_t;
typedef struct { uint8_t type,val[6]; } ble_addr_t;
typedef struct { ble_addr_t address; } receiver_sender_t;
typedef struct { bool ble_connected; ble_addr_t ble_mac; uint16_t ble_conn_handle; } system_state_t;
static unsigned mock_bits;
static int mock_count,ap_rc,conn_rc,send_rc,create_rc;
static bool mock_connected,ap_event_enabled,peer_matches,stop_ap;
static int ap_calls,conn_calls,send_calls,unregister_calls,delete_calls,delay_calls;
static int64_t ticks;
static char sent_ssid[33],sent_password[65];
static void (*event_handler)(void *,esp_event_base_t,int32_t,void *);
static void (*worker)(void *);
static const char *esp_err_to_name(int e) { (void)e; return "mock"; }
static bool system_state_get_ble_connected(void) { return mock_connected; }
static bool system_state_get_snapshot(system_state_t *s) {
    s->ble_connected=mock_connected; s->ble_mac=(ble_addr_t){0,{peer_matches?42:43}}; s->ble_conn_handle=7; return true;
}
static size_t receiver_senders_snapshot(receiver_sender_t *out,size_t count) {
    assert(count==1); out->address=(ble_addr_t){0,{42}}; return mock_count;
}
static EventGroupHandle_t xEventGroupCreate(void) { return &mock_bits; }
static EventBits_t xEventGroupSetBits(EventGroupHandle_t g,unsigned bits) { return *g|=bits; }
static EventBits_t xEventGroupClearBits(EventGroupHandle_t g,unsigned bits) { unsigned old=*g; *g&=~bits; return old; }
static EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return *g; }
static EventBits_t xEventGroupWaitBits(EventGroupHandle_t g,unsigned b,int clear,int all,unsigned time) {
    (void)b;(void)clear;(void)all;(void)time;
    if(stop_ap) event_handler(NULL,WIFI_EVENT,WIFI_EVENT_AP_STOP,NULL);
    return *g;
}
static int esp_event_loop_create_default(void) { return ESP_OK; }
static int esp_event_handler_instance_register(int base,int id,void (*cb)(void *,esp_event_base_t,int32_t,void *),void *arg,void **instance) {
    (void)base;(void)id;(void)arg; event_handler=cb; *instance=(void *)1; return ESP_OK;
}
static int esp_event_handler_instance_unregister(int b,int id,void *h) { (void)b;(void)id;(void)h; ++unregister_calls; event_handler=NULL; return ESP_OK; }
static int receiver_wifi_ap_start(const char *ssid,const char *pw) {
    assert(event_handler!=NULL); assert(strcmp(ssid,"test_ap")==0 && strcmp(pw,"12345678")==0);
    ++ap_calls; if(ap_rc==0 && ap_event_enabled) event_handler(NULL,WIFI_EVENT,WIFI_EVENT_AP_START,NULL); return ap_rc;
}
static int receiver_connect_device(const ble_addr_t *a) { assert(ap_calls==1 && a->val[0]==42); ++conn_calls; if(conn_rc==0) mock_connected=true; return conn_rc; }
static int receiver_send_wifi_credentials(const char *ssid,const char *pw,void (*cb)(const ble_addr_t *,int,void *),void *arg) {
    assert(mock_connected && peer_matches && (mock_bits&BIT0) && !(mock_bits&BIT1));
    ++send_calls; strcpy(sent_ssid,ssid); strcpy(sent_password,pw); if(send_rc==0) cb(NULL,0,arg); return send_rc;
}
static int64_t esp_timer_get_time(void) { ticks+=1000000; return ticks; }
static void vTaskDelay(unsigned t) { (void)t; ++delay_calls; }
static void vTaskDelete(void *task) { (void)task; ++delete_calls; }
static int xTaskCreate(void (*fn)(void *),const char *name,unsigned stack,void *arg,unsigned priority,void *handle) {
    (void)name;(void)stack;(void)arg;(void)priority;(void)handle; worker=fn; return create_rc;
}

#define TEST_AP_READY BIT0
#define TEST_AP_STOPPED BIT1

static const char *TAG = "receiver_test";
static _lock_t test_lock;
static bool test_busy;
/* Retained across runs; event callbacks never refer to a deleted task's stack. */
static EventGroupHandle_t ap_events;
static struct {
    ble_addr_t address;
    char ssid[WIFI_CREDENTIAL_SSID_MAX + 1];
    char password[WIFI_CREDENTIAL_PASSWORD_MAX + 1];
} test_input;

static void test_ap_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "AP start confirmed; advertising is enabled");
        xEventGroupSetBits(ap_events, TEST_AP_READY);
    } else if (id == WIFI_EVENT_AP_STOP) {
        xEventGroupSetBits(ap_events, TEST_AP_STOPPED);
    }
}

static void test_wifi_sent(const ble_addr_t *address, int status, void *arg)
{
    (void)address;
    (void)arg;
    if (status == 0) {
        ESP_LOGI(TAG, "Test passed: SSID and password acknowledged by BLE sender");
    } else {
        ESP_LOGE(TAG, "Test Wi-Fi GATT transfer failed; status=%d", status);
    }
}

static void test_task(void *arg)
{
    (void)arg;
    esp_event_handler_instance_t handler = NULL;
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Event loop init failed: %s", esp_err_to_name(err));
        goto done;
    }
    xEventGroupClearBits(ap_events, TEST_AP_READY | TEST_AP_STOPPED);
    /* Register before starting AP, so an early AP_START cannot be missed. */
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                             test_ap_event, NULL, &handler);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP event registration failed: %s", esp_err_to_name(err));
        goto done;
    }
    err = receiver_wifi_ap_start(test_input.ssid, test_input.password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Test AP start failed: %s", esp_err_to_name(err));
        goto done;
    }
    int rc = receiver_connect_device(&test_input.address);
    if (rc != 0) {
        ESP_LOGE(TAG, "Test BLE connection request failed; rc=%d", rc);
        goto done;
    }
    ESP_LOGI(TAG, "AP start requested; connecting to first scanned sender");
    EventBits_t bits = xEventGroupWaitBits(ap_events, TEST_AP_READY | TEST_AP_STOPPED,
                                          pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    if (!(bits & TEST_AP_READY) || (bits & TEST_AP_STOPPED)) {
        ESP_LOGE(TAG, "AP did not become ready or stopped; credentials not sent");
        goto done;
    }

    /* Connection is asynchronous; read the state table without blocking NimBLE. */
    int64_t deadline = esp_timer_get_time() + 6500000;
    for (;;) {
        system_state_t state;
        system_state_get_snapshot(&state);
        if (state.ble_connected) {
            /* This example's sender advertises a public/static address. */
            if (state.ble_mac.type != test_input.address.type ||
                memcmp(state.ble_mac.val, test_input.address.val, sizeof(state.ble_mac.val)) != 0) {
                ESP_LOGE(TAG, "Connected peer differs from first sender; credentials not sent");
                goto done;
            }
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGE(TAG, "BLE connection timed out; credentials not sent");
            goto done;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (xEventGroupGetBits(ap_events) & TEST_AP_STOPPED) {
        ESP_LOGE(TAG, "AP stopped before sending; credentials not sent");
        goto done;
    }
    rc = receiver_send_wifi_credentials(test_input.ssid, test_input.password, test_wifi_sent, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Test Wi-Fi transfer request failed; rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "AP and BLE ready; Wi-Fi credential transfer queued");
    }

done:
    if (handler != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, handler);
    }
    _lock_acquire(&test_lock);
    memset(&test_input, 0, sizeof(test_input));
    test_busy = false;
    _lock_release(&test_lock);
    vTaskDelete(NULL);
}

esp_err_t receiver_test_first_sender(const char *ssid, const char *passwd)
{
    if (!wifi_credentials_valid(ssid, passwd)) {
        return ESP_ERR_INVALID_ARG;
    }
    _lock_acquire(&test_lock);
    if (test_busy || system_state_get_ble_connected()) {
        _lock_release(&test_lock);
        return ESP_ERR_INVALID_STATE;
    }
    receiver_sender_t first;
    if (receiver_senders_snapshot(&first, 1) == 0) {
        _lock_release(&test_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (ap_events == NULL) {
        ap_events = xEventGroupCreate();
        if (ap_events == NULL) {
            _lock_release(&test_lock);
            return ESP_ERR_NO_MEM;
        }
    }
    memset(&test_input, 0, sizeof(test_input));
    test_input.address = first.address;
    memcpy(test_input.ssid, ssid, strlen(ssid));
    memcpy(test_input.password, passwd, strlen(passwd));
    test_busy = true;
    BaseType_t created = xTaskCreate(test_task, "receiver_test", 4096, NULL, 5, NULL);
    if (created != pdPASS) {
        memset(&test_input, 0, sizeof(test_input));
        test_busy = false;
    }
    _lock_release(&test_lock);
    return created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static void setup(void) {
    test_busy=false; mock_bits=0; mock_count=1; ap_rc=0; conn_rc=0; send_rc=0; create_rc=pdPASS;
    mock_connected=false; ap_event_enabled=true; peer_matches=true; stop_ap=false;
    ap_calls=conn_calls=send_calls=unregister_calls=delete_calls=delay_calls=0; ticks=0; worker=NULL;
}
static void run(void) {
    assert(receiver_test_first_sender("test_ap","12345678")==ESP_OK);
    assert(ap_calls==0 && conn_calls==0 && send_calls==0 && worker!=NULL);
    assert(receiver_test_first_sender("test_ap","12345678")==ESP_ERR_INVALID_STATE);
    worker(NULL); assert(!test_busy && delete_calls==1 && unregister_calls==1);
    assert(test_input.password[0]==0);
}
int main(void) {
    setup(); run(); assert(ap_calls==1 && conn_calls==1 && send_calls==1);
    assert(strcmp(sent_ssid,"test_ap")==0 && strcmp(sent_password,"12345678")==0);
    setup(); mock_count=0; assert(receiver_test_first_sender("test_ap","12345678")==ESP_ERR_NOT_FOUND); assert(ap_calls==0);
    setup(); ap_rc=ESP_ERR_INVALID_STATE; run(); assert(conn_calls==0 && send_calls==0);
    setup(); ap_event_enabled=false; run(); assert(conn_calls==1 && send_calls==0);
    setup(); conn_rc=9; run(); assert(send_calls==0);
    setup(); stop_ap=true; run(); assert(send_calls==0);
    setup(); peer_matches=false; run(); assert(send_calls==0);
    setup(); send_rc=15; run(); assert(send_calls==1);
    setup(); create_rc=0; assert(receiver_test_first_sender("test_ap","12345678")==ESP_ERR_NO_MEM); assert(!test_busy);
    setup(); assert(receiver_test_first_sender("test_ap","short")==ESP_ERR_INVALID_ARG); assert(!test_busy);
    puts("PASS: first sender selection, async worker, early AP_START, AP readiness gate, AP/BLE failures, stopped AP, wrong peer, send error, task failure and invalid credentials");
    return 0;
}
