"""主机侧 BLE 接收回归：运行 python3 tests/run_receiver_ble_queue_test.py。

提取生产代码中的组帧、入队、消费及重启逻辑，
使用真实队列和 SafeThread，受控桩模拟 NimBLE mbuf 及系统状态。
不替代 ESP-IDF 完整编译或硬件上的 BLE 并发、重连和压力测试。
"""
from pathlib import Path
import subprocess, tempfile
root=Path(__file__).resolve().parents[1]
b=root/'receive/main'
relay=(b/'data_relay.cpp').read_text()
queue=relay[relay.index('constexpr size_t BLE_DATA_QUEUE_CAPACITY'):relay.index('// 事件按编号逐条保存')]
worker=relay[relay.index('static uint32_t ble_config_read_u32'):relay.index('extern "C" bool data_relay_hid_push')]
transmit=(root/'transmit/main/transmit_config.c').read_text()
transmit_helpers=transmit[transmit.index('static bool ble_config_frame_valid'):transmit.index('uint16_t transmit_config_handle;')]
connect=(b/'receiver_connect.c').read_text()
notify=connect[connect.index('    if (event->type == BLE_GAP_EVENT_NOTIFY_RX)'):connect.index('    if (event->type == BLE_GAP_EVENT_CONNECT)')]
assert 'receiver_config_receive' not in notify
assert 'data_relay_event_push(RECEIVER_EVENT_START_BLE_RECEIVE)' not in connect
cccd=relay[relay.index('static void handle_write_cccd(void)'):relay.index('static void handle_start_ap(void)')]
usb=(b/'receiver_usb.c').read_text()
cdc_callback=usb[usb.index('static void on_line_coding_changed'):usb.index('esp_err_t receiver_usb_init(')]
assert 'case RECEIVER_EVENT_SEND_UART_CONFIG:' in relay
assert 'if (!receiver_send_uart_config())' in relay
assert 'case RECEIVER_EVENT_START_BLE_RECEIVE:\n            handle_start_ble_receive();' in relay
wifi_case=relay[relay.index('        case RECEIVER_HID_FUNC_WIFI:'):relay.index('        case RECEIVER_HID_FUNC_OTA:')]
assert 'hid_receive_task' not in usb
assert 'HID_RECEIVE_DATA_COUNT' not in usb
headers={
'freertos/FreeRTOS.h':'#pragma once\n',
'esp_err.h':'#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERROR_CHECK_WITHOUT_ABORT(x) ((void)(x))\n',
'esp_log.h':'#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n#define ESP_LOG_BUFFER_HEX_LEVEL(...) ((void)0)\n',
'nimble/ble.h':'#pragma once\n#include <stdint.h>\ntypedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;\n',
'host/ble_hs.h':r'''#pragma once
#include <stdint.h>
#include <stddef.h>
#define BLE_HS_CONN_HANDLE_NONE UINT16_MAX
#define BLE_HS_ENOTCONN 7
struct os_mbuf { uint8_t *data; uint16_t len, total; struct os_mbuf *next; };
#define OS_MBUF_PKTLEN(om) ((om)->total)
#ifdef __cplusplus
extern "C" {
#endif
int ble_hs_mbuf_to_flat(const struct os_mbuf *,void *,uint16_t,uint16_t *);
#ifdef __cplusplus
}
#endif
''',
'host/ble_gatt.h':r'''#pragma once
#include "ble_hs.h"
struct ble_gatt_error { int status; };
struct ble_gatt_attr { struct os_mbuf *om; };
#ifdef __cplusplus
extern "C" {
#endif
int ble_gattc_read(uint16_t,uint16_t,int (*)(uint16_t,const struct ble_gatt_error *,struct ble_gatt_attr *,void *),void *);
#ifdef __cplusplus
}
#endif
''',
'lwip/inet.h':'#include <arpa/inet.h>\n',
'lwip/sockets.h':'#include <sys/socket.h>\n',
}
harness=r'''
#include <vector>
#include <mutex>
#include <atomic>
#include <cassert>
#include <cstring>
#include <cstdio>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "ThreadSafeBoundedQueue.h"
#include "safe_thread.h"
#include "receiver_send.h"
#include "data_relay.h"
#include "receiver_def.h"
#include "receiver_usb.h"
#include "system_state.h"
#include "esp_log.h"
static system_state_t state;
static std::mutex state_mutex;
static std::atomic<unsigned> udp_events{0};
static bool flatten_fail=false;
static bool write_ok=true;
static std::vector<uint8_t> written_frame;
static uint16_t written_handle;
static unsigned write_calls=0;
static std::vector<uint8_t> posted_events;
static uint8_t last_status;
static unsigned terminated=0;
static unsigned saved_addresses=0;
static int save_error=0;
static ble_addr_t saved_address;
static nvs_config_t persisted={};
static unsigned saved_fields=0;
extern "C" esp_err_t nvs_config_write_field(const char *name,size_t offset,size_t size,const void *data,size_t length){
 assert(offset+size<=sizeof(persisted) && length==size);
 assert(state_mutex.try_lock());state_mutex.unlock();
 ++saved_fields;
 if(!save_error)memcpy(reinterpret_cast<uint8_t *>(&persisted)+offset,data,size);
 if(!strcmp(name,"ble_mac")){
  assert(offset==offsetof(nvs_config_t,ble_mac) && size==sizeof(ble_addr_t));
  ++saved_addresses;memcpy(&saved_address,data,size);
 }
 return save_error;
}
extern "C" void system_state_lock(){state_mutex.lock();}
extern "C" void system_state_unlock(){state_mutex.unlock();}
extern "C" system_state_t *system_state_get(){return &state;}
extern "C" bool data_relay_event_push(uint8_t event){if(event==RECEIVER_EVENT_START_UDP){++udp_events;}else{posted_events.push_back(event);}return true;}
#define BLE_ERR_REM_USER_CONN_TERM 19
static void send_connection_status(uint8_t status){last_status=status;}
static int ble_gap_terminate(uint16_t,uint8_t){++terminated;return 0;}
extern "C" bool receiver_ble_send_data(uint16_t handle,const void *data,uint16_t length){
 ++write_calls;written_handle=handle;
 written_frame.assign((const uint8_t *)data,(const uint8_t *)data+length);
 return write_ok;
}
extern "C" int ble_gattc_read(uint16_t,uint16_t,int (*)(uint16_t,const ble_gatt_error *,ble_gatt_attr *,void *),void *){return 0;}
extern "C" int ble_hs_mbuf_to_flat(const os_mbuf *om,void *data,uint16_t length,uint16_t *){
 if(flatten_fail)return -1;
 size_t offset=0;
 for(;om;om=om->next){if(offset+om->len>length)return -1;memcpy((uint8_t *)data+offset,om->data,om->len);offset+=om->len;}
 return offset==length?0:-1;
}
'''+transmit_helpers+queue+r'''
SafeThread ble_receive_thread;
'''+worker+cccd+r'''
static const char *TAG="test_usb";
static constexpr int CDC_EVENT_LINE_CODING_CHANGED=3;
struct cdc_line_coding_t {uint32_t bit_rate;uint8_t stop_bits,parity,data_bits;};
struct cdcacm_event_t {int type;struct {const cdc_line_coding_t *p_line_coding;} line_coding_changed_data;};
'''+cdc_callback+r'''
#define BLE_GAP_EVENT_NOTIFY_RX 1
struct ble_gap_event { int type; struct {uint16_t conn_handle;os_mbuf *om;} notify_rx; };
static int notify_callback(ble_gap_event *event){
'''+notify+r'''
return 0;
}
static bool wait_port(uint16_t port){
 for(int i=0;i<1000;++i){
  {std::lock_guard<std::mutex> lock(state_mutex);if(state.remote_port==port)return true;}
  SafeThread::msDelay(1);
 }
 return false;
}
static void apply_wifi_command(uint8_t sub_function_code,const std::vector<uint8_t> &body){
 uint8_t empty=0;
 const uint8_t data_length=(uint8_t)body.size();
 const uint8_t *payload=body.empty()?&empty:body.data();
 switch(RECEIVER_HID_FUNC_WIFI){
'''+wifi_case+r'''
 }
}
int main(){
 // 使用真实中继分支：模式变化才重启，自动模式只保存密码，自定义模式应用密码。
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{1});assert(state.use_custom_wifi_credentials);
 assert(posted_events.size()==1);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{1});assert(posted_events.size()==1);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{2});assert(state.use_custom_wifi_credentials);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{0});assert(!state.use_custom_wifi_credentials);
 assert(posted_events.size()==2);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{0});assert(posted_events.size()==2);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,{'m','y','_','a','p'});assert(!strcmp(state.ssid,"my_ap"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,{});assert(!strcmp(state.ssid,"my_ap"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,std::vector<uint8_t>(33,'x'));assert(!strcmp(state.ssid,"my_ap"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,{'a',0,'b'});assert(!strcmp(state.ssid,"my_ap"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{'1','2','3','4','5','6','7','8'});assert(!strcmp(state.pass,"12345678"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{'s','h','o','r','t'});assert(!strcmp(state.pass,"12345678"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,std::vector<uint8_t>(59,'x'));assert(!strcmp(state.pass,"12345678"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{'1','2','3',0,'5','6','7','8'});assert(!strcmp(state.pass,"12345678"));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{});assert(state.pass[0]==0 && state.pass[7]==0);
 assert(posted_events==std::vector<uint8_t>(3,RECEIVER_EVENT_WIFI_AP));
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{1});assert(posted_events.size()==4);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{'1','2','3','4','5','6','7','8'});
 assert(!strcmp(state.pass,"12345678") && posted_events.size()==5);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{});
 assert(state.pass[0]==0 && posted_events.size()==6);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,std::vector<uint8_t>(WIFI_SSID_MAX,'s'));
 assert(strlen(persisted.ssid)==WIFI_SSID_MAX);
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,{'a','p'});
 for(size_t i=2;i<sizeof(persisted.ssid);++i)assert(persisted.ssid[i]==0);
 assert(persisted.use_custom_wifi_credentials && !strcmp(persisted.pass, state.pass));
 assert(!strcmp(persisted.ssid,state.ssid));
 unsigned before_invalid=saved_fields;
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_SSID,{});
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_SET_PASS,{'x'});
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{2});
 assert(saved_fields==before_invalid);
 save_error=27;apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{0});
 assert(!state.use_custom_wifi_credentials && persisted.use_custom_wifi_credentials);save_error=0;
 apply_wifi_command(RECEIVER_HID_SUB_WIFI_AP_DEFAULT,{0});assert(!persisted.use_custom_wifi_credentials);
 posted_events.clear();

 // 直接运行迁移后的生产写入函数，确认帧头、长度和二进制数据不变。
 state.ble_config_handle=41;
 const uint8_t outgoing[]={192,168,4,2};
 assert(receiver_config_write(BLE_CONFIG_FUNC_IPV4,outgoing,sizeof(outgoing)));
 assert(written_handle==41 && written_frame==std::vector<uint8_t>({'B','L','E',2,4,192,168,4,2}));
 assert(ble_config_frame_valid(written_frame.data(),written_frame.size()));
 assert(!ble_config_frame_valid(nullptr,9));
 for(size_t n=0;n<written_frame.size();++n)assert(!ble_config_frame_valid(written_frame.data(),n));
 auto bad_frame=written_frame;bad_frame[0]='X';assert(!ble_config_frame_valid(bad_frame.data(),bad_frame.size()));
 bad_frame=written_frame;bad_frame.push_back(0);assert(!ble_config_frame_valid(bad_frame.data(),bad_frame.size()));
 const unsigned calls_before=write_calls;
 assert(!receiver_config_write(0x7f,nullptr,1) && write_calls==calls_before);
 assert(receiver_config_write(0x7f,nullptr,0));
 assert(written_frame==std::vector<uint8_t>({'B','L','E',0x7f,0}));
 std::vector<uint8_t> max_payload(BLE_CONFIG_DATA_MAX);
 for(size_t i=0;i<max_payload.size();++i)max_payload[i]=(uint8_t)i;
 assert(receiver_config_write(0x7f,max_payload.data(),(uint8_t)max_payload.size()));
 assert(written_frame.size()==BLE_CONFIG_FRAME_MAX && written_frame[4]==BLE_CONFIG_DATA_MAX);
 assert(memcmp(written_frame.data()+BLE_CONFIG_HEADER_SIZE,max_payload.data(),max_payload.size())==0);
 assert(ble_config_frame_valid(written_frame.data(),written_frame.size()));
 write_ok=false;assert(!receiver_config_write(0x7f,nullptr,0));write_ok=true;
 // 串口参数取自同一份状态快照，长度为 7；未配置时不提交 BLE 写入。
 const unsigned uart_calls_before=write_calls;
 assert(!receiver_send_uart_config() && write_calls==uart_calls_before);
 state.baud_rate=115200;state.data_bits=8;state.stop_bits=0;state.parity=0;
 assert(receiver_send_uart_config());
 assert(written_handle==41 && written_frame==std::vector<uint8_t>({'B','L','E',1,7,0,1,0xc2,0,8,0,0}));
 assert(ble_config_frame_valid(written_frame.data(),written_frame.size()));
 // 后三项必须按状态取值，不能固定为 8N1；高位波特率用于检查完整 32 位打包。
 state.baud_rate=0x12345678;state.data_bits=7;state.stop_bits=2;state.parity=1;
 assert(receiver_send_uart_config());
 assert(written_frame==std::vector<uint8_t>({'B','L','E',1,7,0x12,0x34,0x56,0x78,7,2,1}));
 state.data_bits=4;assert(!receiver_send_uart_config());
 state.data_bits=9;assert(!receiver_send_uart_config());
 state.data_bits=8;state.stop_bits=3;assert(!receiver_send_uart_config());
 state.stop_bits=0;state.parity=5;assert(!receiver_send_uart_config());
 // USB CDC 的停止位和校验位编码逐项保持，覆盖全部协议组合而不替发送端假定硬件支持范围。
 for(uint8_t bits=5;bits<=8;++bits){
  for(uint8_t stop=BLE_CONFIG_STOP_BITS_1;stop<=BLE_CONFIG_STOP_BITS_2;++stop){
   for(uint8_t parity=BLE_CONFIG_PARITY_NONE;parity<=BLE_CONFIG_PARITY_SPACE;++parity){
    state.data_bits=bits;state.stop_bits=stop;state.parity=parity;
    assert(receiver_send_uart_config());
    assert(written_frame.size()==12 && written_frame[9]==bits && written_frame[10]==stop && written_frame[11]==parity);
   }
  }
 }
 state.data_bits=8;write_ok=false;assert(!receiver_send_uart_config());write_ok=true;
 // 实际 USB 回调只更新完整状态并投递事件，不能同步等待 BLE；重复通知不重复投递。
 cdc_line_coding_t coding{57600,1,2,7};
 cdcacm_event_t coding_event{CDC_EVENT_LINE_CODING_CHANGED,{&coding}};
 const unsigned before_cdc=write_calls;
 on_line_coding_changed(0,&coding_event);
 assert(state.baud_rate==57600 && state.data_bits==7 && state.stop_bits==1 && state.parity==2);
 assert(write_calls==before_cdc && posted_events==std::vector<uint8_t>({RECEIVER_EVENT_SEND_UART_CONFIG}));
 on_line_coding_changed(0,&coding_event);assert(posted_events.size()==1);
 const unsigned before_persist=saved_fields;
 // 与事件线程相同，回调返回后调用真实发送函数，核对采集到的四个参数。
 assert(receiver_send_uart_config());
 assert(written_frame==std::vector<uint8_t>({'B','L','E',1,7,0,0,0xe1,0,7,1,2}));
 assert(saved_fields==before_persist+4 && persisted.baud_rate==57600 && persisted.data_bits==7 && persisted.stop_bits==1 && persisted.parity==2);
 on_line_coding_changed(0,nullptr);
 coding.data_bits=16;on_line_coding_changed(0,&coding_event);
 coding.data_bits=7;coding.bit_rate=0;on_line_coding_changed(0,&coding_event);
 coding.bit_rate=9600;coding.stop_bits=3;on_line_coding_changed(0,&coding_event);
 coding.stop_bits=1;coding.parity=5;on_line_coding_changed(0,&coding_event);
 assert(state.baud_rate==57600 && state.data_bits==7 && state.stop_bits==1 && state.parity==2);
 assert(posted_events.size()==1);posted_events.clear();
 // 对照发送端实际大端编码和接收端实际解码，包含高位以排除 16 位截断。
 const uint32_t numbers[]={0,999,1000,9999,10000,65535,0x12345678,UINT32_MAX};
 uint8_t encoded[4];
 for(uint32_t number:numbers){ble_config_write_u32(encoded,number);assert(ble_config_read_u32(encoded)==number);}
 ble_config_write_u32(encoded,0x12345678);
 const uint8_t expected_encoded[]={0x12,0x34,0x56,0x78};
 assert(memcmp(encoded,expected_encoded,4)==0);
 state.ble_conn_handle=7;
 uint8_t ip_frame[]={'B','L','E',2,4,192,168,4,2};
 os_mbuf tail={ip_frame+4,5,5,nullptr};os_mbuf head={ip_frame,4,9,&tail};
 ble_gap_event event={BLE_GAP_EVENT_NOTIFY_RX,{7,&head}};
 assert(notify_callback(&event)==0);
 memset(ip_frame,0,sizeof(ip_frame));
 std::vector<uint8_t> item;
 assert(ble_data_queue.try_pop(item));assert(item.size()==9 && item[5]==192 && item[8]==2);
 assert(!data_relay_ble_push(nullptr));
 os_mbuf empty={nullptr,0,0,nullptr};assert(!data_relay_ble_push(&empty));
 uint8_t large[BLE_CONFIG_FRAME_MAX+1]={};os_mbuf over={large,sizeof(large),sizeof(large),nullptr};assert(!data_relay_ble_push(&over));
 over.len=over.total=BLE_CONFIG_FRAME_MAX;assert(data_relay_ble_push(&over));assert(ble_data_queue.try_pop(item) && item.size()==BLE_CONFIG_FRAME_MAX);
 uint8_t value=0;os_mbuf one={&value,1,1,nullptr};
 flatten_fail=true;assert(!data_relay_ble_push(&one));assert(ble_data_queue.empty());flatten_fail=false;
 for(unsigned i=0;i<BLE_DATA_QUEUE_CAPACITY;++i){value=i;assert(data_relay_ble_push(&one));}
 assert(!data_relay_ble_push(&one));
 for(unsigned i=0;i<BLE_DATA_QUEUE_CAPACITY;++i){assert(ble_data_queue.try_pop(item));assert(item[0]==i);}
 uint8_t ip[]={'B','L','E',2,4,192,168,4,2};os_mbuf ip_om={ip,9,9,nullptr};
 uint8_t port[]={'B','L','E',3,4,0,0,0x10,0xE1};os_mbuf port_om={port,9,9,nullptr};
 assert(data_relay_ble_push(&ip_om));assert(data_relay_ble_push(&port_om));
 assert(state.remote_port==0 && udp_events==0);
 handle_start_ble_receive();assert(wait_port(4321));ble_receive_thread.stop(true);
 assert(!strcmp(state.remote_ip,"192.168.4.2") && udp_events==1);
 port[7]=0x15;port[8]=0xB3;assert(data_relay_ble_push(&port_om));
 handle_start_ble_receive();assert(wait_port(5555));
 handle_start_ble_receive();ble_receive_thread.stop(true);assert(udp_events==2);
 // 无效帧后放一条合法端口作为消费屏障，确认坏包不修改端点或额外投递事件。
 const std::vector<std::vector<uint8_t>> invalid_frames = {
  {'B','L','E',2},                            // 帧头不足 5 字节。
  {'X','L','E',2,4,10,0,0,1},                // 错误帧头。
  {'B','L','E',2,4,10,0,0},                  // 声明长度大于实际长度。
  {'B','L','E',2,3,10,0,0,1},                // 实际长度大于声明长度。
  {'B','L','E',2,3,10,0,0},                  // IPv4 数据不足 4 字节。
  {'B','L','E',2,4,0,0,0,0},                 // 未指定地址。
  {'B','L','E',2,4,255,255,255,255},         // 广播地址。
  {'B','L','E',2,4,224,0,0,1},               // 组播地址。
  {'B','L','E',3,0},                         // 端口数据为空。
  {'B','L','E',3,4,0,0,3,231},               // 端口低于 1000。
  {'B','L','E',3,4,0,0,39,16},               // 端口高于 9999。
  {'B','L','E',3,4,0,1,3,232},               // 不得截断 32 位整数后接受。
  {'B','L','E',0x7f,4,10,0,0,1},            // 未知功能码。
 };
 // 每批不超过队列容量，避免把队列满丢包误认为协议拒绝。
 for (const auto &frame : invalid_frames) {
  os_mbuf bad={(uint8_t *)frame.data(),(uint16_t)frame.size(),(uint16_t)frame.size(),nullptr};
  assert(data_relay_ble_push(&bad));
  ++port[8];assert(data_relay_ble_push(&port_om));
  handle_start_ble_receive();assert(wait_port(ble_config_read_u32(port+5)));
  ble_receive_thread.stop(true);
  assert(!strcmp(state.remote_ip,"192.168.4.2"));
 }
 assert(udp_events==2+invalid_frames.size());
 // IPv4 更新必须清除旧端口，且不主动启动 UDP。
 ip[8]=3;assert(data_relay_ble_push(&ip_om));
 handle_start_ble_receive();assert(wait_port(0));ble_receive_thread.stop(true);
 assert(!strcmp(state.remote_ip,"192.168.4.3") && udp_events==2+invalid_frames.size());
 state.ble_config_cccd_handle=12;
 write_ok=false;handle_write_cccd();assert(saved_addresses==0);assert(posted_events.empty() && terminated==1 && last_status==RECEIVER_HID_CONNECT_FAILED);
 state.await_ble_mac={1,{1,2,3,4,5,6}};
 write_ok=true;handle_write_cccd();assert(saved_addresses==1 && !memcmp(&saved_address,&state.await_ble_mac,sizeof(saved_address)));assert(posted_events==std::vector<uint8_t>({RECEIVER_EVENT_START_BLE_RECEIVE,RECEIVER_EVENT_SEND_UART_CONFIG,RECEIVER_EVENT_WIFI_AP}) && last_status==RECEIVER_HID_CONNECT_SUCCESS);
 posted_events.clear();save_error=27;handle_write_cccd();
 assert(saved_addresses==2 && last_status==RECEIVER_HID_CONNECT_SUCCESS && terminated==1);
 posted_events.clear();state.ble_config_cccd_handle=0;handle_write_cccd();assert(posted_events.empty());
 puts("PASS: configuration framing/validation, endian conversion, byte-vector copying, FIFO/full queue, limits/errors, async parsing, restart, CCCD startup success/failure");
}
'''
with tempfile.TemporaryDirectory(prefix='receiver-ble-test-') as temp:
 t=Path(temp)
 for name,body in headers.items():
  p=t/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(body)
 (t/'test.cpp').write_text(harness)
 subprocess.run(['g++','-std=c++17','-pthread','-DLOG_LEVEL=0','-I'+str(t),'-I'+str(b),str(t/'test.cpp'),str(b/'safe_thread.cpp'),'-o',str(t/'test')],check=True)
 subprocess.run([str(t/'test')],check=True,timeout=10)
