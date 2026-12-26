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
#define ESP_ERR_TIMEOUT 3
#define ESP_ERROR_CHECK(x) assert((x)==ESP_OK)
''',
    'host/ble_hs.h': '#pragma once\n#define BLE_HS_CONN_HANDLE_NONE 0xffff\nstruct ble_gatt_access_ctxt;\nstruct ble_gap_event;\n',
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
#include <mutex>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>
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
static std::atomic<unsigned> endpoint_requests{0}, send_attempts{0};
static std::atomic<bool> block_send{false};
static std::mutex uart_mutex;
static std::vector<uint8_t> uart_bytes;
extern "C" void transmit_config_send_endpoint(){++endpoint_requests;}
extern "C" esp_err_t transmit_uart_send(const uint8_t *data,size_t n,size_t *written){
 std::lock_guard<std::mutex> lock(uart_mutex);*written=std::min(n,size_t(3));
 uart_bytes.insert(uart_bytes.end(),data,data+*written);return *written==n?ESP_OK:ESP_FAIL;
}
uint32_t esp_random(){return 4231;}
static ssize_t relay_sendto(int fd,const void *data,size_t size,int flags,const sockaddr *peer,socklen_t length){
 ++send_attempts;if(block_send){errno=EAGAIN;return -1;}return ::sendto(fd,data,size,flags,peer,length);
}
#define sendto relay_sendto
#include "RELAY_SOURCE"
#undef sendto
template<class F> void until(F condition){
 auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
 while(!condition()){
  assert(std::chrono::steady_clock::now()<deadline);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
 }
}
static void dispatch(uint8_t event){
 assert(data_relay_event_push(event));assert(data_relay_event_push(255));until([]{return event_queue.empty();});
}
static int peer_socket(uint16_t *port){
 int fd=socket(AF_INET,SOCK_DGRAM,0);assert(fd>=0);sockaddr_in a={};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 assert(bind(fd,(sockaddr*)&a,sizeof(a))==0);socklen_t n=sizeof(a);assert(getsockname(fd,(sockaddr*)&a,&n)==0);*port=ntohs(a.sin_port);return fd;
}
static std::vector<uint8_t> receive_packet(int fd,uint16_t source_port){
 fd_set reads;FD_ZERO(&reads);FD_SET(fd,&reads);timeval wait={3,0};assert(select(fd+1,&reads,nullptr,nullptr,&wait)==1);
 uint8_t bytes[2048];sockaddr_in from={};socklen_t n=sizeof(from);ssize_t size=recvfrom(fd,bytes,sizeof(bytes),0,(sockaddr*)&from,&n);
 assert(size>0 && ntohs(from.sin_port)==source_port);return {bytes,bytes+size};
}
static void send_packet(int fd,uint16_t port,const std::vector<uint8_t> &data){
 sockaddr_in a={};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);a.sin_port=htons(port);
 assert(sendto(fd,data.data(),data.size(),0,(sockaddr*)&a,sizeof(a))==(ssize_t)data.size());
}
int main(){
 assert(system_state_init()==ESP_OK);
 system_state_lock();auto *s=system_state_get();
 assert(s->ble_conn_handle==0xffff && s->ble_config_handle==0 && s->baud_rate==115200);
 assert(s->local_port==0 && s->remote_port==0 && !s->wifi_connected);
 strcpy(s->ssid,"event-ap");strcpy(s->pass,"12345678");system_state_unlock();
 assert(system_state_init()==ESP_OK);
 for(uint8_t i=0;i<10;++i)assert(data_relay_event_push(i));assert(!data_relay_event_push(99));
 for(uint8_t i=0;i<10;++i){uint8_t v;assert(event_queue.try_pop(v)&&v==i);}
 assert(data_relay_init()==ESP_OK);dispatch(TRANSMIT_EVENT_WIFI_STA);assert(sta_requests==1);
 assert(!uart_receive_thread.isRunning() && !udp_receive_thread.isRunning());
 system_state_lock();s->wifi_connected=true;strcpy(s->local_ip,"127.0.0.1");system_state_unlock();
 dispatch(TRANSMIT_EVENT_SEND_ENDPOINT);assert(endpoint_requests==1);
 uint16_t local=data_relay_local_port();assert(local==5231);
 assert(!uart_receive_thread.isRunning() && !udp_receive_thread.isRunning());
 dispatch(TRANSMIT_EVENT_SEND_ENDPOINT);assert(endpoint_requests==2 && data_relay_local_port()==local);
 uint16_t port,other_port;int peer=peer_socket(&port),other=peer_socket(&other_port);
 assert(data_relay_udp_start("bad",port)==ESP_ERR_INVALID_ARG);
 assert(data_relay_udp_start("127.0.0.1",port)==ESP_OK);dispatch(255);
 assert(uart_receive_thread.isRunning() && udp_receive_thread.isRunning());
 uint8_t byte=7;assert(data_relay_uart_push(&byte,1));assert(receive_packet(peer,local)==std::vector<uint8_t>{7});
 // 对端过滤、超长包丢弃和 UART 部分发送保持原行为。
 send_packet(other,local,{99});send_packet(peer,local,std::vector<uint8_t>(1025,99));send_packet(peer,local,{1,2,3,4,5});
 until([]{std::lock_guard<std::mutex> lock(uart_mutex);return uart_bytes.size()==5;});
 {std::lock_guard<std::mutex> lock(uart_mutex);assert((uart_bytes==std::vector<uint8_t>{1,2,3,4,5}));}
 // 在途发送失败时重建两线程，仍向新对端续发同一包，监听端口保持一致。
 block_send=true;unsigned attempts=send_attempts;byte=8;assert(data_relay_uart_push(&byte,1));until([&]{return send_attempts>attempts;});
 assert(data_relay_udp_start("127.0.0.1",other_port)==ESP_OK);dispatch(255);block_send=false;
 assert(receive_packet(other,local)==std::vector<uint8_t>{8});
 // 断网事件只回收 socket/线程，保留端口与待发队列；联网事件重新启动。
 system_state_lock();s->wifi_connected=false;system_state_unlock();dispatch(TRANSMIT_EVENT_START_UDP);
 assert(!uart_receive_thread.isRunning() && !udp_receive_thread.isRunning() && data_relay_local_port()==local);
 byte=9;assert(data_relay_uart_push(&byte,1));system_state_lock();s->wifi_connected=true;system_state_unlock();dispatch(TRANSMIT_EVENT_START_UDP);
 assert(receive_packet(other,local)==std::vector<uint8_t>{9});
 // 绑定冲突不能静默换端口，失败后可通过下一事件恢复。
 system_state_lock();s->local_port=port;system_state_unlock();dispatch(TRANSMIT_EVENT_START_UDP);
 assert(!uart_receive_thread.isRunning() && !udp_receive_thread.isRunning() && data_relay_local_port()==port);
 system_state_lock();s->local_port=local;system_state_unlock();dispatch(TRANSMIT_EVENT_START_UDP);
 assert(uart_receive_thread.isRunning() && udp_receive_thread.isRunning());
 system_state_lock();s->wifi_connected=false;system_state_unlock();dispatch(TRANSMIT_EVENT_START_UDP);
 event_thread.stop(true);uart_send_thread.stop(true);close(peer);close(other);
 puts("PASS: event-driven endpoint/UDP, socket rebuild, thread arguments, in-flight retry, peer filtering, bind failure");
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
