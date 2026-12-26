"""发送端 STA 回归：编译完整 Wi-Fi 源码及真实 GATT 凭据解析，驱动与事件使用受控桩。"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
headers = {
    'esp_err.h': '''#pragma once
#include <assert.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_NO_MEM 3
#define ESP_ERR_TIMEOUT 4
#define ESP_ERROR_CHECK(x) assert((x)==ESP_OK)
inline const char *esp_err_to_name(int){return "mock";}
''',
    'sys/lock.h': '''#pragma once
#include <mutex>
using _lock_t=std::mutex;
inline void _lock_acquire(_lock_t *m){m->lock();}
inline void _lock_release(_lock_t *m){m->unlock();}
''',
    'sdkconfig.h': '#pragma once\n#define CONFIG_RECEIVE_WIFI_MAXIMUM_RETRY 2\n',
    'esp_event.h': '''#pragma once
using esp_event_base_t=const char *;
inline const char *WIFI_EVENT="wifi", *IP_EVENT="ip";
#define ESP_EVENT_ANY_ID -1
using event_handler_t=void (*)(void *,esp_event_base_t,int,void *);
int esp_event_loop_create_default();
int esp_event_handler_register(esp_event_base_t,int,event_handler_t,void *);
''',
    'esp_netif.h': '''#pragma once
#include <stdint.h>
struct esp_ip4_addr_t {uint32_t addr;};
struct ip_event_got_ip_t {struct {esp_ip4_addr_t ip,netmask,gw;} ip_info;};
#define IP_EVENT_STA_GOT_IP 10
#define IP_EVENT_STA_LOST_IP 11
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(ip) ((unsigned char *)&((ip)->addr))[0],((unsigned char *)&((ip)->addr))[1],((unsigned char *)&((ip)->addr))[2],((unsigned char *)&((ip)->addr))[3]
int esp_netif_init();
void *esp_netif_create_default_wifi_sta();
''',
    'esp_wifi.h': '''#pragma once
#include <stdint.h>
struct wifi_config_t {struct {uint8_t ssid[32],password[64];struct {int authmode;} threshold;} sta;};
struct wifi_init_config_t {int unused;};
struct wifi_event_sta_disconnected_t {uint16_t reason;};
#define WIFI_INIT_CONFIG_DEFAULT() {0}
#define WIFI_AUTH_WPA2_PSK 2
#define WIFI_AUTH_OPEN 0
#define WIFI_STORAGE_RAM 0
#define WIFI_MODE_STA 1
#define WIFI_IF_STA 0
#define WIFI_EVENT_STA_START 1
#define WIFI_EVENT_STA_STOP 2
#define WIFI_EVENT_STA_CONNECTED 3
#define WIFI_EVENT_STA_DISCONNECTED 4
#define WIFI_REASON_ASSOC_LEAVE 8
int esp_wifi_init(const wifi_init_config_t *);
int esp_wifi_set_storage(int);
int esp_wifi_set_mode(int);
int esp_wifi_stop();
int esp_wifi_disconnect();
#define ESP_ERR_WIFI_NOT_CONNECT 5
int esp_wifi_start();
int esp_wifi_connect();
int esp_wifi_set_config(int,const wifi_config_t *);
''',
    'esp_log.h': '#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n',
}
gatt = (root / 'transmit/main/gatt_svr.c').read_text()
helper = gatt[gatt.index('/* Copy the complete mbuf chain'):gatt.index('void\ngatt_svr_register_cb')]
relay = (root / 'transmit/main/data_relay.cpp').read_text()
sta_handler = relay[relay.index('static void handle_start_sta'):relay.index('static void event_task')]
harness = r'''
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <arpa/inet.h>
#include "system_state.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
static system_state_t state={};
static std::mutex state_mutex;
static bool state_locked;
extern "C" system_state_t *system_state_get(){assert(state_locked);return &state;}
extern "C" void system_state_lock(){state_mutex.lock();state_locked=true;}
extern "C" void system_state_unlock(){state_locked=false;state_mutex.unlock();}
static int initializations,interfaces,registrations,connects;
static int disconnect_error,config_error,start_error,connect_error;
static int starts,disconnects;
static std::vector<std::string> calls;
static wifi_config_t applied;
int esp_netif_init(){assert(!state_locked);return 0;}
int esp_event_loop_create_default(){return ESP_ERR_INVALID_STATE;}
void *esp_netif_create_default_wifi_sta(){++interfaces;return &interfaces;}
int esp_wifi_init(const wifi_init_config_t *){++initializations;return 0;}
int esp_wifi_set_storage(int storage){assert(storage==WIFI_STORAGE_RAM);return 0;}
int esp_wifi_set_mode(int mode){assert(mode==WIFI_MODE_STA);return 0;}
int esp_event_handler_register(esp_event_base_t,int,event_handler_t,void *){++registrations;return 0;}
int esp_wifi_stop(){assert(false);return 0;}
int esp_wifi_disconnect(){assert(!state_locked);++disconnects;calls.push_back("disconnect");return disconnect_error;}
int esp_wifi_set_config(int,const wifi_config_t *c){assert(!state_locked);calls.push_back("config");applied=*c;return config_error;}
int esp_wifi_start(){assert(!state_locked);++starts;calls.push_back("driver_start");return start_error;}
int esp_wifi_connect(){assert(!state_locked);calls.push_back("connect");++connects;return connect_error;}
#include "WIFI_SOURCE"
struct os_mbuf {std::vector<uint8_t> data;};
#define OS_MBUF_PKTLEN(om) ((om)->data.size())
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 13
#define BLE_ATT_ERR_UNLIKELY 14
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 19
#define BLE_ATT_ERR_INSUFFICIENT_RES 17
static bool copy_error;
int ble_hs_mbuf_to_flat(os_mbuf *om,void *out,size_t max,void *){
 if(copy_error || om->data.size()>max)return -1;
 memcpy(out,om->data.data(),om->data.size());return 0;
}
#define BLE_GATT_ACCESS_OP_READ_CHR 1
#define BLE_GATT_ACCESS_OP_WRITE_CHR 2
#define BLE_ATT_ERR_READ_NOT_PERMITTED 2
#define BLE_ATT_ERR_WRITE_NOT_PERMITTED 3
#include "transmit_def.h"
using ble_uuid_t=int;
struct TestUuid {int u;};
static TestUuid gatt_svr_device_type_uuid{1},gatt_svr_mac_uuid{2},gatt_svr_ipv4_uuid{3},
 gatt_svr_port_uuid{4},gatt_svr_wifi_ssid_uuid{5},gatt_svr_wifi_password_uuid{6};
static const char *gatt_svr_device_type="esp_transmit", *gatt_svr_mac="mock";
struct TestChr {const ble_uuid_t *uuid;};
struct ble_gatt_access_ctxt {int op;os_mbuf *om;TestChr *chr;};
int ble_uuid_cmp(const ble_uuid_t *a,const ble_uuid_t *b){return *a-*b;}
int os_mbuf_append(os_mbuf *,const void *,size_t){return 0;}
int data_relay_udp_start(const char *,uint16_t){return 0;}
static bool queue_full;
static std::vector<uint8_t> events;
bool data_relay_event_push(uint8_t event){if(queue_full)return false;events.push_back(event);return true;}
GATT_HELPER
STA_HANDLER
int write_credential(const std::string &s,bool ssid){
 os_mbuf om{{s.begin(),s.end()}};
 TestChr chr{ssid?&gatt_svr_wifi_ssid_uuid.u:&gatt_svr_wifi_password_uuid.u};
 ble_gatt_access_ctxt ctxt{BLE_GATT_ACCESS_OP_WRITE_CHR,&om,&chr};
 return gatt_svc_access(0,0,&ctxt,nullptr);
}
void event(esp_event_base_t base,int id,void *data=nullptr){wifi_event_handler(nullptr,base,id,data);}
void got_ip(){ip_event_got_ip_t ip={};ip.ip_info.ip.addr=inet_addr("192.168.4.2");event(IP_EVENT,IP_EVENT_STA_GOT_IP,&ip);}
int main(){
 assert(transmit_wifi_start("valid", "12345678")==ESP_ERR_INVALID_STATE);
 assert(transmit_wifi_init()==ESP_OK && transmit_wifi_init()==ESP_OK);
 assert(initializations==1 && interfaces==1 && registrations==3 && starts==1 && connects==0);
 event(WIFI_EVENT,WIFI_EVENT_STA_START);assert(connects==0);
 assert(transmit_wifi_start(nullptr, "")==ESP_ERR_INVALID_ARG);
 assert(transmit_wifi_start("", "")==ESP_ERR_INVALID_ARG);
 assert(write_credential("12345678",false)==BLE_ATT_ERR_VALUE_NOT_ALLOWED);
 assert(write_credential("",true)==BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
 assert(write_credential(std::string(33,'s'),true)==BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
 assert(write_credential(std::string("ab\0cd",5),true)==BLE_ATT_ERR_VALUE_NOT_ALLOWED);
 assert(write_credential("valid",true)==0 && !strcmp(state.ssid,"valid") && connects==0 && events.empty());
 assert(write_credential("short",false)==BLE_ATT_ERR_VALUE_NOT_ALLOWED && state.pass[0]==0);
 copy_error=true;assert(write_credential("other",true)==BLE_ATT_ERR_UNLIKELY);copy_error=false;
 assert(!strcmp(state.ssid,"valid"));
 // GATT 仅保存和入队，空密码也投递；事件处理才快照最新值并发起连接。
 calls.clear();assert(write_credential("",false)==0 && calls.empty());
 assert(events.size()==1 && events.back()==TRANSMIT_EVENT_WIFI_STA && connects==0);
 disconnect_error=ESP_ERR_WIFI_NOT_CONNECT;handle_start_sta();disconnect_error=0;
 assert((calls==std::vector<std::string>{"disconnect","config","connect"}));
 assert(applied.sta.threshold.authmode==WIFI_AUTH_OPEN && connects==1 && starts==1 && !state.wifi_has_ip);
 event(WIFI_EVENT,WIFI_EVENT_STA_START);assert(connects==1);
 event(WIFI_EVENT,WIFI_EVENT_STA_CONNECTED);assert(state.wifi_connected && !state.wifi_has_ip);
 got_ip();assert(state.wifi_has_ip && !strcmp(state.local_ip,"192.168.4.2"));
 event(IP_EVENT,IP_EVENT_STA_LOST_IP);assert(state.wifi_connected && !state.wifi_has_ip);
 got_ip();
 // 队列满返回 ATT 资源不足，保留新凭据；重试可再次投递。
 calls.clear();queue_full=true;
 assert(write_credential("12345678",false)==BLE_ATT_ERR_INSUFFICIENT_RES);
 assert(!strcmp(state.pass,"12345678") && calls.empty() && events.size()==1);
 queue_full=false;assert(write_credential("12345678",false)==0 && events.size()==2);
 assert(write_credential("next",true)==0 && calls.empty());handle_start_sta();
 assert(!memcmp(applied.sta.ssid,"next",4) && !memcmp(applied.sta.password,"12345678",8));
 assert((calls==std::vector<std::string>{"disconnect","config","connect"}));
 assert(!state.wifi_connected && !state.wifi_has_ip && starts==1 && connects==2);
 // 模拟主动断开事件晚于新 connect 返回，不能额外 connect 或消耗重试次数。
 wifi_event_sta_disconnected_t own_disconnect{WIFI_REASON_ASSOC_LEAVE};
 event(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&own_disconnect);assert(connects==2);
 got_ip();wifi_event_sta_disconnected_t disconnected{7};
 event(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&disconnected);assert(connects==3 && !state.wifi_has_ip);
 event(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&disconnected);assert(connects==4);
 event(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&disconnected);assert(connects==4 && !s_accept_events);
 assert(write_credential(std::string(64,'x'),false)==BLE_ATT_ERR_VALUE_NOT_ALLOWED);
 assert(write_credential(std::string(65,'a'),false)==BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
 assert(write_credential(std::string(32,'s'),true)==0);
 assert(write_credential(std::string(64,'A'),false)==0);handle_start_sta();
 assert(applied.sta.ssid[31]=='s' && applied.sta.password[63]=='A');
 assert(applied.sta.threshold.authmode==WIFI_AUTH_WPA2_PSK && initializations==1 && starts==1);
 calls.clear();disconnect_error=ESP_FAIL;
 assert(transmit_wifi_start("next","87654321")==ESP_FAIL);
 assert((calls==std::vector<std::string>{"disconnect"}));disconnect_error=0;
 calls.clear();config_error=ESP_FAIL;
 assert(transmit_wifi_start("next","87654321")==ESP_FAIL);
 assert((calls==std::vector<std::string>{"disconnect","config"}));config_error=0;
 calls.clear();connect_error=ESP_FAIL;
 assert(transmit_wifi_start("next","87654321")==ESP_FAIL);
 assert((calls==std::vector<std::string>{"disconnect","config","connect"}));connect_error=0;
 assert(transmit_wifi_start("next","87654321")==ESP_OK);
 assert(starts==1 && initializations==1);
 puts("PASS: separate STA init/connect, inline GATT validation/event enqueue/full, credential snapshot, DHCP/retries/errors");
}
'''.replace('WIFI_SOURCE', str(root / 'transmit/main/wifi_station.c')).replace('GATT_HELPER', helper).replace('STA_HANDLER', sta_handler)
with tempfile.TemporaryDirectory(prefix='transmit-wifi-') as directory:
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
