"""发送端同步 indication 回归：真实 KeyWaitQueue、NOTIFY_TX 分支及端点发送函数。"""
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
relay = (root / 'transmit/main/data_relay.cpp').read_text()
endpoint = relay[relay.index('static void handle_send_endpoint'):relay.index('static void handle_start_udp')]
harness = r"""
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include "system_state.h"
#include "data_relay.h"
#include "transmit_config.h"
static system_state_t state={};
static std::mutex state_mutex;
static thread_local bool locked;
extern "C" system_state_t *system_state_get(){assert(locked);return &state;}
extern "C" void system_state_lock(){state_mutex.lock();assert(!locked);locked=true;}
extern "C" void system_state_unlock(){assert(locked);locked=false;state_mutex.unlock();}
static bool queue_full;
static std::vector<uint8_t> events;
extern "C" bool data_relay_event_push(uint8_t event){assert(!locked);if(queue_full)return false;events.push_back(event);return true;}
extern "C" esp_err_t transmit_uart_request_config(uint32_t,uint8_t,uint8_t,uint8_t){return ESP_OK;}
static void ack(int status,uint16_t conn=0,uint16_t attr=42,bool indication=true){
 ble_gap_event e={};e.type=BLE_GAP_EVENT_NOTIFY_TX;e.notify_tx={conn,attr,indication,status};transmit_config_gap_event(&e);
}
static std::mutex indications_mutex;
static std::vector<std::vector<uint8_t>> indications;
static std::atomic<int> mode{0},submit_error{0};
static std::atomic<bool> flat_failure{false};
os_mbuf *ble_hs_mbuf_from_flat(const void *p,size_t n){
 if(flat_failure)return nullptr;
 auto om=new os_mbuf;if(n){auto b=(const uint8_t*)p;om->data.assign(b,b+n);}return om;
}
int ble_gatts_indicate_custom(uint16_t conn,uint16_t handle,os_mbuf *om){
 assert(!locked && conn==0 && handle==42);
 {std::lock_guard<std::mutex> lock(indications_mutex);indications.push_back(om->data);}
 delete om;
 // 同步回调覆盖回调先于发送函数 pop 的顺序。
 if(mode==1)ack(BLE_HS_EDONE);else if(mode==2)ack(77);
 return submit_error;
}
int ble_hs_mbuf_to_flat(os_mbuf *om,void *out,size_t max,void *){if(om->data.size()>max)return -1;memcpy(out,om->data.data(),om->data.size());return 0;}
int os_mbuf_append(os_mbuf *om,const void *data,size_t n){auto p=(const uint8_t*)data;om->data.insert(om->data.end(),p,p+n);return 0;}
#include "CONFIG_SOURCE"
uint32_t esp_random(){return 4231;}
ENDPOINT_SOURCE
static size_t calls(){std::lock_guard<std::mutex> lock(indications_mutex);return indications.size();}
template<class F> static void until(F condition){
 auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
 while(!condition()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
}
static void connect(){ble_gap_event e={};e.type=BLE_GAP_EVENT_CONNECT;e.connect={0,0};transmit_config_gap_event(&e);}
int main(){
 state.ble_conn_handle=BLE_HS_CONN_HANDLE_NONE;state.ble_config_handle=42;
 transmit_config_init();uint8_t bytes[]={1,2,3};
 assert(!transmit_ble_send_data(42,bytes,3) && calls()==0);connect();
 assert(!transmit_ble_send_data(0,bytes,3));assert(!transmit_ble_send_data(42,nullptr,1));
 assert(!transmit_ble_send_data(42,bytes,BLE_CONFIG_FRAME_MAX+1) && calls()==0);
 flat_failure=true;assert(!transmit_ble_send_data(42,bytes,3));flat_failure=false;
 submit_error=9;assert(!transmit_ble_send_data(42,bytes,3));submit_error=0;
 mode=1;assert(transmit_ble_send_data(42,bytes,3));assert(transmit_ble_send_data(42,nullptr,0));
 // 非终态、其他连接/句柄以及 notification 不能唤醒当前 indication。
 mode=0;size_t n=calls();bool result=false;std::atomic<bool> done{false};
 std::thread sender([&]{result=transmit_ble_send_data(42,bytes,3);done=true;});until([&]{return calls()==n+1;});
 ack(0);ack(BLE_HS_EDONE,1);ack(BLE_HS_EDONE,0,43);ack(BLE_HS_EDONE,0,42,false);
 std::this_thread::sleep_for(std::chrono::milliseconds(20));assert(!done);
 ack(BLE_HS_EDONE);sender.join();assert(result);
 mode=2;assert(!transmit_ble_send_data(42,bytes,3));
 // 超时不取消底层 indication；旧终态到达前禁止新提交，旧成功不能完成下一笔。
 mode=0;n=calls();auto start=std::chrono::steady_clock::now();assert(!transmit_ble_send_data(42,bytes,3));
 assert(std::chrono::steady_clock::now()-start>=std::chrono::milliseconds(250));
 assert(calls()==n+1 && !transmit_ble_send_data(42,bytes,3) && calls()==n+1);
 ack(BLE_HS_EDONE);n=calls();done=false;
 std::thread next([&]{result=transmit_ble_send_data(42,bytes,3);done=true;});until([&]{return calls()==n+1;});
 std::this_thread::sleep_for(std::chrono::milliseconds(20));assert(!done);ack(77);next.join();assert(!result);
 // 断连明确发布失败，立即结束等待；新连接能够继续发送。
 n=calls();std::thread disconnected([&]{result=transmit_ble_send_data(42,bytes,3);});until([&]{return calls()==n+1;});
 ble_gap_event e={};e.type=BLE_GAP_EVENT_DISCONNECT;transmit_config_gap_event(&e);disconnected.join();assert(!result);
 assert(!transmit_ble_send_data(42,bytes,3));connect();mode=1;
 bool first=false,second=false;std::thread a([&]{first=transmit_ble_send_data(42,bytes,3);});
 std::thread b([&]{second=transmit_ble_send_data(42,bytes,3);});a.join();b.join();assert(first && second);
 // 实际端点处理函数先发送 IP 并 pop，成功后才发送端口；两帧完成后再推送 UDP 事件。
 system_state_lock();strcpy(state.local_ip,"127.0.0.1");state.local_port=0;system_state_unlock();
 mode=0;n=calls();events.clear();std::thread endpoint_sender(handle_send_endpoint);
 until([&]{return calls()==n+1;});assert(events.empty());ack(BLE_HS_EDONE);
 until([&]{return calls()==n+2;});assert(events.empty());ack(BLE_HS_EDONE);endpoint_sender.join();
 assert(events==std::vector<uint8_t>{TRANSMIT_EVENT_START_UDP});
 {std::lock_guard<std::mutex> lock(indications_mutex);
  assert(indications[n]==(std::vector<uint8_t>{'B','L','E',BLE_CONFIG_FUNC_IPV4,4,127,0,0,1}));
  assert(indications[n+1]==(std::vector<uint8_t>{'B','L','E',BLE_CONFIG_FUNC_UDP_PORT,4,0,0,0x14,0x6f}));}
 mode=2;events.clear();handle_send_endpoint();assert(events.empty());
 puts("PASS: real KeyWaitQueue push/pop, terminal ACK/error, timeout/late ACK, disconnect, serial sends, IP/port ordering");
}
""".replace('CONFIG_SOURCE', str(root / 'transmit/main/transmit_config.c')).replace('ENDPOINT_SOURCE', endpoint)
with tempfile.TemporaryDirectory(prefix='transmit-sendwait-') as directory:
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
