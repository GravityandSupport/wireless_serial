"""发送端端点事件回归：真实 BLE 上报和 GATT 分支，受控 NimBLE 队列/确认。"""
from pathlib import Path
import ast
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
# 共用事件测试的最小平台头，不运行其测试入口。
for node in ast.parse((root / 'tests/run_transmit_event_state_test.py').read_text()).body:
    if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == 'headers' for t in node.targets):
        headers = ast.literal_eval(node.value)
headers['esp_err.h'] += '''
#define ESP_ERR_NOT_SUPPORTED 4
#define ESP_ERR_INVALID_STATE 5
'''
headers['host/ble_hs.h'] = r'''#pragma once
#include <stdint.h>
#include <vector>
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_EDONE 14
#define BLE_GAP_EVENT_CONNECT 1
#define BLE_GAP_EVENT_DISCONNECT 2
#define BLE_GAP_EVENT_SUBSCRIBE 3
#define BLE_GAP_EVENT_NOTIFY_TX 4
#define BLE_GATT_ACCESS_OP_READ_CHR 1
#define BLE_GATT_ACCESS_OP_WRITE_CHR 2
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 13
#define BLE_ATT_ERR_UNLIKELY 14
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 19
#define BLE_ATT_ERR_INSUFFICIENT_RES 17
#define BLE_ATT_ERR_READ_NOT_PERMITTED 2
#define BLE_ATT_ERR_WRITE_NOT_PERMITTED 3
using ble_uuid_t=int;
struct TestChr {const ble_uuid_t *uuid;};
struct os_mbuf {std::vector<uint8_t> data;};
#define OS_MBUF_PKTLEN(om) ((om)->data.size())
struct ble_gatt_access_ctxt {int op;os_mbuf *om;TestChr *chr;};
struct ble_gap_event {
 int type;
 struct {int status;uint16_t conn_handle;} connect;
 struct {uint16_t conn_handle,attr_handle;bool cur_indicate,prev_indicate;} subscribe;
 struct {uint16_t conn_handle,attr_handle;bool indication;int status;} notify_tx;
};
os_mbuf *ble_hs_mbuf_from_flat(const void *,size_t);
int ble_gatts_indicate_custom(uint16_t,uint16_t,os_mbuf *);
int ble_hs_mbuf_to_flat(os_mbuf *,void *,size_t,void *);
int os_mbuf_append(os_mbuf *,const void *,size_t);
'''
headers['nimble/nimble_port.h'] = r'''#pragma once
struct ble_npl_event {void (*callback)(ble_npl_event *);bool queued;};
struct ble_npl_eventq {};
struct ble_npl_callout {};
ble_npl_eventq *nimble_port_get_dflt_eventq();
void ble_npl_event_init(ble_npl_event *,void (*)(ble_npl_event *),void *);
void ble_npl_eventq_put(ble_npl_eventq *,ble_npl_event *);
void ble_npl_callout_init(ble_npl_callout *,ble_npl_eventq *,void (*)(ble_npl_event *),void *);
int ble_npl_callout_reset(ble_npl_callout *,unsigned);
unsigned ble_npl_time_ms_to_ticks32(unsigned);
'''
gatt = (root / 'transmit/main/gatt_svr.c').read_text()
gatt = gatt[gatt.index('/* Copy the complete mbuf chain'):gatt.index('void\ngatt_svr_register_cb')]
harness = r'''
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include "system_state.h"
#include "data_relay.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
static system_state_t state={};static bool locked;
extern "C" system_state_t *system_state_get(){assert(locked);return &state;}
extern "C" void system_state_lock(){assert(!locked);locked=true;}
extern "C" void system_state_unlock(){assert(locked);locked=false;}
static bool queue_full;
static std::vector<uint8_t> events;
extern "C" bool data_relay_event_push(uint8_t event){assert(!locked);if(queue_full)return false;events.push_back(event);return true;}
extern "C" esp_err_t transmit_uart_request_config(uint32_t,uint8_t,uint8_t,uint8_t){return ESP_OK;}
static std::vector<ble_npl_event *> host_events;
static ble_npl_eventq host_queue;
ble_npl_eventq *nimble_port_get_dflt_eventq(){return &host_queue;}
void ble_npl_event_init(ble_npl_event *e,void (*cb)(ble_npl_event *),void *){e->callback=cb;e->queued=false;}
void ble_npl_eventq_put(ble_npl_eventq *,ble_npl_event *e){if(!e->queued){e->queued=true;host_events.push_back(e);}}
void ble_npl_callout_init(ble_npl_callout *,ble_npl_eventq *,void (*)(ble_npl_event *),void *){}
int ble_npl_callout_reset(ble_npl_callout *,unsigned){return 0;}
unsigned ble_npl_time_ms_to_ticks32(unsigned v){return v;}
os_mbuf *ble_hs_mbuf_from_flat(const void *p,size_t n){auto b=(const uint8_t*)p;return new os_mbuf{{b,b+n}};}
static std::vector<std::vector<uint8_t>> indications;
int ble_gatts_indicate_custom(uint16_t conn,uint16_t handle,os_mbuf *om){
 assert(!locked && conn==0 && handle==42);indications.push_back(om->data);delete om;return 0;
}
int ble_hs_mbuf_to_flat(os_mbuf *om,void *out,size_t max,void *){if(om->data.size()>max)return -1;memcpy(out,om->data.data(),om->data.size());return 0;}
int os_mbuf_append(os_mbuf *om,const void *data,size_t n){auto p=(const uint8_t*)data;om->data.insert(om->data.end(),p,p+n);return 0;}
#include "CONFIG_SOURCE"
struct TestUuid {int u;};
static TestUuid gatt_svr_device_type_uuid{1},gatt_svr_mac_uuid{2},gatt_svr_ipv4_uuid{3},
 gatt_svr_port_uuid{4},gatt_svr_wifi_ssid_uuid{5},gatt_svr_wifi_password_uuid{6};
static const char *gatt_svr_device_type="esp_transmit", *gatt_svr_mac="mock";
static int ble_uuid_cmp(const ble_uuid_t *a,const ble_uuid_t *b){return *a-*b;}
GATT_SOURCE
static void drain_host(){while(!host_events.empty()){auto e=host_events.front();host_events.erase(host_events.begin());e->queued=false;e->callback(e);}}
static void ack(int status){ble_gap_event e={};e.type=BLE_GAP_EVENT_NOTIFY_TX;e.notify_tx={0,42,true,status};transmit_config_gap_event(&e);}
static int write_port(const std::string &text){os_mbuf om{{text.begin(),text.end()}};TestChr chr{&gatt_svr_port_uuid.u};ble_gatt_access_ctxt c{BLE_GATT_ACCESS_OP_WRITE_CHR,&om,&chr};return gatt_svc_access(0,0,&c,nullptr);}
int main(){
 state.ble_conn_handle=BLE_HS_CONN_HANDLE_NONE;state.ble_config_handle=42;
 transmit_config_init();ble_gap_event e={};e.type=BLE_GAP_EVENT_CONNECT;e.connect={0,0};transmit_config_gap_event(&e);
 e={};e.type=BLE_GAP_EVENT_SUBSCRIBE;e.subscribe={0,42,true,false};transmit_config_gap_event(&e);
 state.wifi_connected=true;strcpy(state.local_ip,"127.0.0.1");
 report_endpoint(nullptr);assert(events==std::vector<uint8_t>{TRANSMIT_EVENT_SEND_ENDPOINT});assert(indications.empty());
 state.local_port=5231;transmit_config_send_endpoint();assert(indications.empty());drain_host();report_endpoint(nullptr);
 assert(indications.size()==1 && indications[0]==(std::vector<uint8_t>{'B','L','E',BLE_CONFIG_FUNC_IPV4,4,127,0,0,1}));
 report_endpoint(nullptr);assert(indications.size()==1);ack(0);report_endpoint(nullptr);assert(indications.size()==1);
 ack(BLE_HS_EDONE);report_endpoint(nullptr);
 assert(indications.size()==2 && indications[1]==(std::vector<uint8_t>{'B','L','E',BLE_CONFIG_FUNC_UDP_PORT,4,0,0,0x14,0x6f}));
 assert(events.size()==1);ack(99);report_endpoint(nullptr);assert(indications.size()==3 && indications[1]==indications[2]);
 ack(BLE_HS_EDONE);queue_full=true;report_endpoint(nullptr);assert(events.size()==1 && report_requested);
 queue_full=false;report_endpoint(nullptr);assert(events.back()==TRANSMIT_EVENT_START_UDP && !report_requested);
 size_t n=events.size();report_endpoint(nullptr);assert(events.size()==n && indications.size()==3);
 // 掉线通过事件回收 UDP；端口写入只更新状态并投递，不直接执行 socket 操作。
 state.wifi_connected=false;report_endpoint(nullptr);assert(events.size()==n+1 && events.back()==TRANSMIT_EVENT_START_UDP);
 n=events.size();assert(write_port("0")!=0 && write_port("65536")!=0 && events.size()==n);
 assert(write_port("4321")==0 && state.remote_port==4321 && events.back()==TRANSMIT_EVENT_START_UDP);
 queue_full=true;assert(write_port("5432")==BLE_ATT_ERR_INSUFFICIENT_RES && state.remote_port==5432);
 puts("PASS: BLE IP/port order and ACK gate, retry/queue-full, UDP trigger, inline GATT port event");
}
'''.replace('CONFIG_SOURCE', str(root / 'transmit/main/transmit_config.c')).replace('GATT_SOURCE', gatt)
with tempfile.TemporaryDirectory(prefix='transmit-endpoint-') as directory:
    temp = Path(directory)
    for name, content in headers.items():
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    source = temp / 'test.cpp'
    source.write_text(harness)
    binary = temp / 'test'
    subprocess.run(['g++', '-std=c++17', '-pthread', '-I' + str(temp),
                    '-I' + str(root / 'transmit/main'), str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=15)
