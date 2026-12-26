"""发送端事件/状态回归：完整中继、真实状态模块及队列/线程，平台接口使用主机桩。"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
headers = {
    'esp_err.h': '''#pragma once
#include <cassert>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_NO_MEM 2
#define ESP_ERROR_CHECK(x) assert((x)==ESP_OK)
''',
    'host/ble_hs.h': '#pragma once\n#define BLE_HS_CONN_HANDLE_NONE 0xffff\n',
    'sdkconfig.h': '#pragma once\n#define CONFIG_TRANSMIT_UART_BAUD_RATE 115200\n',
    'freertos/FreeRTOS.h': '#pragma once\n#define portMAX_DELAY 0xffffffff\n#define pdTRUE 1\n',
    'freertos/semphr.h': '''#pragma once
#include <mutex>
using StaticSemaphore_t = std::mutex;
using SemaphoreHandle_t = std::mutex *;
inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s){return s;}
inline int xSemaphoreTake(SemaphoreHandle_t s,unsigned){s->lock();return 1;}
inline int xSemaphoreGive(SemaphoreHandle_t s){s->unlock();return 1;}
''',
    'esp_netif_ip_addr.h': '#pragma once\n#include <stdint.h>\ntypedef struct { uint32_t addr; } esp_ip4_addr_t;\n',
    'esp_log.h': '#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n',
    'esp_random.h': '#pragma once\n#include <stdint.h>\nuint32_t esp_random(void);\n',
    'lwip/inet.h': '#pragma once\n#include <arpa/inet.h>\n',
    'lwip/sockets.h': '#pragma once\n#include <sys/socket.h>\n',
}
harness = r'''
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <arpa/inet.h>
#include <pthread.h>
// 主机线程栈下限高于固件；仅在测试链接时扩大实际栈，保持固件参数不变。
extern "C" int __real_pthread_attr_setstacksize(pthread_attr_t *, size_t);
extern "C" int __wrap_pthread_attr_setstacksize(pthread_attr_t *attr, size_t size){
 return __real_pthread_attr_setstacksize(attr, size < 262144 ? 262144 : size);
}
#include "system_state.h"
#include "wifi_station.h"
#include "transmit_uart.h"
static std::atomic<unsigned> sta_requests{0};
extern "C" esp_err_t transmit_wifi_start(const char *ssid,const char *pass){
 assert(!strcmp(ssid,"event-ap") && !strcmp(pass,"12345678"));++sta_requests;return ESP_OK;
}
extern "C" esp_err_t transmit_uart_send(const uint8_t *,size_t n,size_t *written){
 *written=n;return ESP_OK;
}
uint32_t esp_random(){return 4231;}
#include "RELAY_SOURCE"
template<class F> void until(F condition){
 auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
 while(!condition()){
  assert(std::chrono::steady_clock::now()<deadline);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
 }
}
int main(){
 assert(system_state_init()==ESP_OK);
 system_state_lock();auto *s=system_state_get();
 assert(s->ble_conn_handle==0xffff && s->ble_config_handle==0);
 assert(s->baud_rate==115200 && s->data_bits==8 && s->stop_bits==0 && s->parity==0);
 assert(s->local_port==0 && s->remote_port==0);
 assert(!strcmp(s->local_ip,"0.0.0.0") && !strcmp(s->remote_ip,"0.0.0.0"));
 s->ble_conn_handle=0;s->ble_config_handle=42;system_state_unlock();
 assert(system_state_init()==ESP_OK);
 system_state_lock();assert(s->ble_conn_handle==0 && s->ble_config_handle==42);system_state_unlock();
 // 真实互斥量保护跨线程读改写，重复初始化不能重置状态。
 auto increment=[]{for(int i=0;i<1000;++i){system_state_lock();++system_state_get()->baud_rate;system_state_unlock();}};
 std::thread a(increment),b(increment);a.join();b.join();
 system_state_lock();assert(s->baud_rate==117200);system_state_unlock();
 // 真实事件队列容量、FIFO、丢新事件及关闭语义。
 for(uint8_t i=0;i<10;++i)assert(data_relay_event_push(i));
 assert(!data_relay_event_push(99));
 for(uint8_t i=0;i<10;++i){uint8_t v=99;assert(event_queue.try_pop(v) && v==i);}
 event_queue.close();assert(!data_relay_event_push(1));event_queue.open();
 assert(data_relay_udp_start("127.0.0.1",4321)==ESP_OK);
 system_state_lock();assert(!strcmp(s->remote_ip,"127.0.0.1") && s->remote_port==4321);system_state_unlock();
 assert(data_relay_udp_start("bad",12)==ESP_ERR_INVALID_ARG);
 system_state_lock();assert(s->remote_port==4321);system_state_unlock();
 // 未取得 IP 时中继保持空闲，不创建 socket；模拟 Wi-Fi 回调发布 IP 后再监听。
 assert(data_relay_init()==ESP_OK);
 system_state_lock();strcpy(s->ssid,"event-ap");strcpy(s->pass,"12345678");system_state_unlock();
 assert(data_relay_event_push(TRANSMIT_EVENT_WIFI_STA));until([]{return sta_requests==1;});
 std::this_thread::sleep_for(std::chrono::milliseconds(50));assert(data_relay_local_port()==0);
 system_state_lock();s->wifi_has_ip=true;strcpy(s->local_ip,"127.0.0.1");system_state_unlock();
 until([]{return data_relay_local_port()!=0;});
 system_state_lock();assert(!strcmp(s->local_ip,"127.0.0.1") && s->local_port==5231);system_state_unlock();
 assert(data_relay_event_push(TRANSMIT_EVENT_SEND_ENDPOINT));
 assert(data_relay_event_push(TRANSMIT_EVENT_UART_CONFIG_RECEIVED));
 assert(data_relay_event_push(TRANSMIT_EVENT_START_UDP));
 assert(data_relay_event_push(255));until([]{return event_queue.empty();});
 assert(event_thread.isRunning());
 assert(data_relay_init()==ESP_OK && data_relay_local_port()==5231);
 event_thread.stop(false);uart_receive_thread.stop(false);udp_receive_thread.stop(false);uart_send_thread.stop(false);
 event_thread.stop(true);uart_receive_thread.stop(true);udp_receive_thread.stop(true);uart_send_thread.stop(true);
 assert(data_relay_local_port()==0);
 system_state_lock();assert(!strcmp(s->local_ip,"127.0.0.1") && s->remote_port==4321);system_state_unlock();
 puts("PASS: transmit event FIFO/full/close/dispatch, state defaults/mutex/idempotence, UDP state publish/clear");
}
'''.replace('RELAY_SOURCE', str(root / 'transmit/main/data_relay.cpp'))
with tempfile.TemporaryDirectory(prefix='transmit-event-state-') as directory:
    temp = Path(directory)
    for name, content in headers.items():
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    source = temp / 'test.cpp'
    source.write_text(harness)
    binary = temp / 'test'
    subprocess.run(['g++', '-std=c++17', '-pthread', '-I' + str(temp),
                    '-I' + str(root / 'transmit/main'), str(source),
                    str(root / 'transmit/main/system_state.c'),
                    str(root / 'receive/main/safe_thread.cpp'), '-Wl,--wrap=pthread_attr_setstacksize', '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=15)
