"""使用生产扫描完成回调验证自动选址；受控后端不替代硬件 BLE 联调。"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'receive/main/receiver_scan.cpp').read_text()
callback = source[source.index('static int scan_gap_event(struct ble_gap_event *event, void *arg)\n{'):source.index('static int ble_scan_once')]
helper = source[source.index('static bool same_address'):source.index('static void inspect_advertisement')]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
using esp_err_t = int;
struct ble_addr_t { uint8_t type; uint8_t val[6]; };
struct ble_gap_event { int type; int disc; struct { int reason; } disc_complete; };
constexpr int ESP_OK=0, BLE_GAP_EVENT_DISC=1, BLE_GAP_EVENT_DISC_COMPLETE=2;
constexpr uint16_t BLE_HS_CONN_HANDLE_NONE=65535;
constexpr int RECEIVER_HID_FUNC_BLE=0x2001, RECEIVER_HID_SUB_BLE_SCAN=1;
constexpr int RECEIVER_HID_SCAN_COMPLETED=1, RECEIVER_EVENT_CONNECT_BLE=3;
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static std::mutex scan_mutex;
static std::vector<ble_addr_t> ble_device_list;
static struct {uint16_t ble_conn_handle; ble_addr_t await_ble_mac;} state;
static bool locked, event_ok=true, connect_during_read;
static unsigned reads, events, reports;
static int read_error;
static ble_addr_t saved;
static void system_state_lock(){assert(!locked);locked=true;}
static void system_state_unlock(){assert(locked);locked=false;}
static auto system_state_get(){assert(locked);return &state;}
static void inspect_advertisement(const int *){}
static void receiver_usb_send_hid(int,int,uint8_t *status,int){assert(*status==RECEIVER_HID_SCAN_COMPLETED);++reports;}
static esp_err_t read_address(void *data,size_t size){
 assert(!locked && size==sizeof(saved));++reads;
 if(connect_during_read)state.ble_conn_handle=4;
 if(!read_error)memcpy(data,&saved,size);
 return read_error;
}
#define NVS_CONFIG_READ(member,data,size) read_address(data,size)
static bool data_relay_event_push(int event){assert(!locked && event==RECEIVER_EVENT_CONNECT_BLE);++events;return event_ok;}
'''
cases = r'''
int main(){
 const ble_addr_t first={1,{1,2,3,4,5,6}}, last={1,{6,5,4,3,2,1}};
 ble_gap_event complete={};complete.type=BLE_GAP_EVENT_DISC_COMPLETE;
 auto run=[&](){reads=events=reports=0;assert(scan_gap_event(&complete,nullptr)==0);assert(!locked && reports==1);};
 state.ble_conn_handle=BLE_HS_CONN_HANDLE_NONE;
 run();assert(reads==0 && events==0);
 ble_device_list={first,last};saved=last;
 state.ble_conn_handle=0;run();assert(reads==0 && events==0);
 state.ble_conn_handle=BLE_HS_CONN_HANDLE_NONE;
 run();assert(reads==1 && events==1 && same_address(&state.await_ble_mac,&last));
 // 相同 MAC、不同地址类型不能匹配历史设备。
 saved.type=0;run();assert(events==1 && same_address(&state.await_ble_mac,&first));
 saved={1,{9,9,9,9,9,9}};run();assert(events==1 && same_address(&state.await_ble_mac,&first));
 saved=last;read_error=27;run();assert(events==1 && same_address(&state.await_ble_mac,&first));
 read_error=0;event_ok=false;run();assert(events==1 && same_address(&state.await_ble_mac,&last));
 // 读取缓存期间连接已建立时，不覆盖新链路的待连接地址，也不再投递。
 state.await_ble_mac=first;connect_during_read=true;run();
 assert(reads==1 && events==0 && same_address(&state.await_ble_mac,&first));
 puts("PASS: 自动选址优先历史地址、类型匹配、首项回退、空结果、已连接、读失败、队列满及连接竞态");
}
'''
with tempfile.TemporaryDirectory(prefix='receiver-scan-') as directory:
    path = Path(directory)
    (path / 'test.cpp').write_text(harness + helper + callback + cases)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread', str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True, timeout=10)
