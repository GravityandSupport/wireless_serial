"""发送端主机回归：编译完整 data_relay.cpp，运行真实队列、SafeThread 和回环 UDP。

受控 Wi-Fi、UART、pthread 配置桩覆盖恢复、过滤和部分发送；不替代 ESP-IDF 编译及硬件并发测试。
"""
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
#define ESP_ERR_NOT_FOUND 2
#define ESP_ERROR_CHECK(x) assert((x)==ESP_OK)
''',
    'esp_netif_ip_addr.h': '#pragma once\n#include <stdint.h>\ntypedef struct { uint32_t addr; } esp_ip4_addr_t;\n',
    'esp_log.h': '#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n',
    'esp_random.h': '#pragma once\n#include <stdint.h>\nuint32_t esp_random(void);\n',
    'esp_pthread.h': '''#pragma once
#include <stddef.h>
#include "esp_err.h"
typedef struct { size_t stack_size; const char *thread_name; } esp_pthread_cfg_t;
esp_err_t esp_pthread_get_cfg(esp_pthread_cfg_t *);
esp_pthread_cfg_t esp_pthread_get_default_config(void);
esp_err_t esp_pthread_set_cfg(const esp_pthread_cfg_t *);
''',
    'lwip/inet.h': '#pragma once\n#include <arpa/inet.h>\n',
    'lwip/sockets.h': '#pragma once\n#include <sys/socket.h>\n',
}
# 完整 C++ UART 源文件也做语法检查，覆盖 C→C++ 迁移后的类型、初始化及清理分支。
headers.update({
    'sys/lock.h': '#pragma once\n#include <mutex>\nusing _lock_t=std::mutex;\nvoid _lock_acquire(_lock_t *);\nvoid _lock_release(_lock_t *);\n',
    'freertos/FreeRTOS.h': '#pragma once\n#define pdMS_TO_TICKS(x) (x)\n',
    'soc/uart_reg.h': '#pragma once\n#define UART_CLKDIV_V 0xfffff\n',
    'sdkconfig.h': '#pragma once\n#define CONFIG_TRANSMIT_UART_BAUD_RATE 115200\n#define CONFIG_TRANSMIT_UART_TX_GPIO 17\n#define CONFIG_TRANSMIT_UART_RX_GPIO 16\n',
    'driver/uart.h': r'''#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#define UART_NUM_1 1
#define UART_BITRATE_MAX 5000000
#define UART_PIN_NO_CHANGE -1
#define ESP_ERR_INVALID_STATE 3
#define ESP_ERR_TIMEOUT 4
#define ESP_ERR_NOT_SUPPORTED 5
enum uart_word_length_t {UART_DATA_5_BITS,UART_DATA_6_BITS,UART_DATA_7_BITS,UART_DATA_8_BITS};
enum uart_parity_t {UART_PARITY_DISABLE,UART_PARITY_ODD,UART_PARITY_EVEN};
enum uart_stop_bits_t {UART_STOP_BITS_1,UART_STOP_BITS_1_5,UART_STOP_BITS_2};
enum uart_hw_flowcontrol_t {UART_HW_FLOWCTRL_DISABLE};
enum uart_sclk_t {UART_SCLK_DEFAULT};
struct uart_config_t {
 int baud_rate;uart_word_length_t data_bits;uart_parity_t parity;uart_stop_bits_t stop_bits;
 uart_hw_flowcontrol_t flow_ctrl;uint8_t rx_flow_ctrl_thresh;uart_sclk_t source_clk;
};
esp_err_t uart_set_word_length(int,uart_word_length_t);
esp_err_t uart_set_stop_bits(int,uart_stop_bits_t);
esp_err_t uart_set_parity(int,uart_parity_t);
esp_err_t uart_set_baudrate(int,int);
esp_err_t uart_get_sclk_freq(uart_sclk_t,uint32_t *);
esp_err_t uart_wait_tx_done(int,int);
esp_err_t uart_param_config(int,const uart_config_t *);
esp_err_t uart_set_pin(int,int,int,int,int);
esp_err_t uart_driver_install(int,int,int,int,void *,int);
esp_err_t uart_driver_delete(int);
int uart_write_bytes(int,const void *,size_t);
''',
    'esp_vfs_dev.h': r'''#pragma once
#define ESP_LINE_ENDINGS_LF 0
void esp_vfs_dev_uart_use_driver(int);
void esp_vfs_dev_uart_port_set_rx_line_endings(int,int);
void esp_vfs_dev_uart_port_set_tx_line_endings(int,int);
''',
})
harness = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#include "wifi_station.h"
#include "transmit_uart.h"
#include "esp_pthread.h"
static std::atomic<bool> wifi_up{false}, uart_blocked{false};
static std::atomic<unsigned> uart_calls{0}, send_failures{0}, send_attempts{0};
static std::mutex uart_mutex;
static std::vector<uint8_t> uart_bytes;
static int get_cfg_result=ESP_ERR_NOT_FOUND, set_cfg_result=ESP_OK, cfg_writes=0;
static esp_pthread_cfg_t last_cfg;
extern "C" esp_err_t transmit_wifi_get_status(transmit_wifi_status_t *status){
 *status={};status->has_ip=wifi_up.load();return ESP_OK;
}
extern "C" esp_err_t transmit_uart_send(const uint8_t *data,size_t size,size_t *written){
 ++uart_calls;*written=0;
 if(uart_blocked)return ESP_FAIL;
 std::lock_guard<std::mutex> lock(uart_mutex);
 // 每次最多接受三字节并报告部分失败，检验调用方严格续传后缀。
 *written=std::min(size,size_t(3));
 uart_bytes.insert(uart_bytes.end(),data,data+*written);
 return *written==size?ESP_OK:ESP_FAIL;
}
esp_err_t esp_pthread_get_cfg(esp_pthread_cfg_t *out){*out={2048,"original"};return get_cfg_result;}
esp_pthread_cfg_t esp_pthread_get_default_config(){return {3072,"default"};}
esp_err_t esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg){++cfg_writes;last_cfg=*cfg;return set_cfg_result;}
uint32_t esp_random(){static std::atomic<unsigned> n{1234};return n++;}
static ssize_t relay_sendto(int fd,const void *data,size_t size,int flags,const struct sockaddr *peer,socklen_t length){
 ++send_attempts;
 unsigned remaining=send_failures.load();
 while(remaining && !send_failures.compare_exchange_weak(remaining,remaining-1)){}
 if(remaining){errno=EAGAIN;return -1;}
 return ::sendto(fd,data,size,flags,peer,length);
}
#define sendto relay_sendto
#include "RELAY_SOURCE"
#undef sendto

template<class F> static void until(F condition){
 auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
 while(!condition()){
  assert(std::chrono::steady_clock::now()<deadline);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
 }
}
static int peer_socket(uint16_t *port){
 int fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);assert(fd>=0);
 sockaddr_in address={};address.sin_family=AF_INET;address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 assert(bind(fd,(sockaddr*)&address,sizeof(address))==0);
 socklen_t size=sizeof(address);assert(getsockname(fd,(sockaddr*)&address,&size)==0);
 *port=ntohs(address.sin_port);return fd;
}
static std::vector<uint8_t> receive(int fd,uint16_t expected_source){
 fd_set reads;FD_ZERO(&reads);FD_SET(fd,&reads);timeval timeout={5,0};
 assert(select(fd+1,&reads,nullptr,nullptr,&timeout)==1);
 uint8_t data[2048];sockaddr_in source={};socklen_t size=sizeof(source);
 ssize_t count=recvfrom(fd,data,sizeof(data),0,(sockaddr*)&source,&size);
 assert(count>0 && ntohs(source.sin_port)==expected_source);
 return {data,data+count};
}
static void send_packet(int fd,uint16_t port,const std::vector<uint8_t> &data){
 sockaddr_in target={};target.sin_family=AF_INET;target.sin_addr.s_addr=htonl(INADDR_LOOPBACK);target.sin_port=htons(port);
 assert(sendto(fd,data.data(),data.size(),0,(sockaddr*)&target,sizeof(target))==(ssize_t)data.size());
}
static size_t received_size(){std::lock_guard<std::mutex> lock(uart_mutex);return uart_bytes.size();}
int main(){
 uint8_t input[1025]={7};std::vector<uint8_t> packet;
 assert(!data_relay_uart_push(nullptr,1) && !data_relay_uart_push(input,0) && !data_relay_uart_push(input,65));
 assert(!data_relay_udp_push(nullptr,1) && !data_relay_udp_push(input,0) && !data_relay_udp_push(input,1025));
 // 两级入口都按值复制，容量固定，满时拒绝新包且不覆盖旧队首。
 for(unsigned i=0;i<10;++i){input[0]=i;assert(data_relay_uart_push(input,64));assert(data_relay_udp_push(input,1024));}
 assert(!data_relay_uart_push(input,1) && !data_relay_udp_push(input,1));input[0]=99;
 for(unsigned i=0;i<10;++i){assert(uart_data_queue.try_pop(packet) && packet.size()==64 && packet[0]==i);
  assert(udp_data_queue.try_pop(packet) && packet.size()==1024 && packet[0]==i);}
 assert(data_relay_udp_start(nullptr,42)==ESP_ERR_INVALID_ARG);
 assert(data_relay_udp_start("bad",42)==ESP_ERR_INVALID_ARG);
 assert(data_relay_udp_start("0.0.0.0",42)==ESP_ERR_INVALID_ARG);
 assert(data_relay_udp_start("127.0.0.1",0)==ESP_ERR_INVALID_ARG);
 assert(data_relay_local_port()==0);
 // 配置失败不得启动半套线程，允许初始化调用方修正后再次尝试。
 get_cfg_result=41;assert(data_relay_init()==41 && cfg_writes==0);
 get_cfg_result=ESP_ERR_NOT_FOUND;set_cfg_result=42;
 assert(data_relay_init()==42 && !uart_receive_thread.isRunning());
 set_cfg_result=ESP_OK;
 uint16_t peer_port,other_port;int peer=peer_socket(&peer_port),other=peer_socket(&other_port);
 assert(data_relay_udp_start("127.0.0.1",peer_port)==ESP_OK);
 for(uint8_t i=0;i<10;++i)assert(data_relay_uart_push(&i,1));
 assert(data_relay_init()==ESP_OK);
 assert(last_cfg.stack_size==3072 && std::strcmp(last_cfg.thread_name,"default")==0);
 until([]{return uart_data_queue.size()==9;});
 uint8_t tail=10;assert(data_relay_uart_push(&tail,1));
 tail=11;assert(!data_relay_uart_push(&tail,1));
 assert(data_relay_local_port()==0);
 wifi_up=true;until([]{return data_relay_local_port()!=0;});
 uint16_t local=data_relay_local_port();assert(local>=1000 && local<=9999);
 for(uint8_t i=0;i<11;++i)assert(receive(peer,local)==std::vector<uint8_t>{i});
 int writes=cfg_writes;assert(data_relay_init()==ESP_OK && cfg_writes==writes && data_relay_local_port()==local);
 // 发送失败期间保留在途数据；目标更新后重试同一份数据，socket 和源端口不变。
 send_failures=100000;unsigned attempts=send_attempts;
 assert(data_relay_uart_push(&tail,1));until([&]{return send_attempts>attempts;});
 assert(data_relay_udp_start("127.0.0.1",other_port)==ESP_OK);send_failures=0;
 assert(receive(other,local)==std::vector<uint8_t>{tail});
 assert(data_relay_udp_start("127.0.0.1",peer_port)==ESP_OK);
 // 外来端点和超长报文不会触发 UART，合法报文逐段续传后字节完全一致。
 send_packet(other,local,{8,8});send_packet(peer,local,std::vector<uint8_t>(1025,9));
 std::this_thread::sleep_for(std::chrono::milliseconds(80));assert(uart_calls==0);
 const std::vector<uint8_t> expected={0,1,2,3,4,5,6,7,8,9,10};
 send_packet(peer,local,expected);until([&]{return received_size()==expected.size();});
 {std::lock_guard<std::mutex> lock(uart_mutex);assert(uart_bytes==expected);uart_bytes.clear();}
 // UART 暂不可用时保留在途包，队列满仍只丢新包；恢复不需要再来新报文唤醒。
 uart_blocked=true;unsigned calls=uart_calls;send_packet(peer,local,{0});until([&]{return uart_calls>calls;});
 for(uint8_t i=1;i<=10;++i)send_packet(peer,local,{i});
 until([]{return udp_data_queue.size()==10;});
 auto dropped=udp_data_queue.dropped_count();send_packet(peer,local,{99});
 until([&]{return udp_data_queue.dropped_count()==dropped+1;});
 assert(udp_data_queue.size()==10);uart_blocked=false;
 until([]{return received_size()==11;});
 {std::lock_guard<std::mutex> lock(uart_mutex);assert(uart_bytes==expected);}
 // 断网后撤销端口发布并重建；未发送包及序列顺序保留。
 wifi_up=false;until([]{return data_relay_local_port()==0;});
 tail=12;assert(data_relay_uart_push(&tail,1));wifi_up=true;
 until([]{return data_relay_local_port()!=0;});
 assert(data_relay_local_port()==local && receive(peer,local)==std::vector<uint8_t>{tail});
 uart_receive_thread.stop(false);udp_receive_thread.stop(false);uart_send_thread.stop(false);
 uart_receive_thread.stop(true);udp_receive_thread.stop(true);uart_send_thread.stop(true);
 assert(data_relay_local_port()==0);close(peer);close(other);
 puts("PASS: full transmit relay, real queues/threads/UDP, FIFO/full/copy, init failures, source filtering, retries, partial UART, Wi-Fi recovery");
}
'''.replace('RELAY_SOURCE', str(root / 'transmit/main/data_relay.cpp'))
with tempfile.TemporaryDirectory(prefix='transmit-relay-test-') as directory:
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
                    str(root / 'receive/main/safe_thread.cpp'), '-o', str(binary)], check=True)
    subprocess.run(['g++', '-std=c++17', '-pthread', '-fsyntax-only',
                    '-I' + str(temp), str(root / 'transmit/main/transmit_uart.cpp')], check=True)
    subprocess.run([str(binary)], check=True, timeout=30)
