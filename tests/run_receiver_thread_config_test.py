"""提取两端真实初始化，验证 start 栈参数、重复初始化和 UDP 资源回收。

使用受控线程/socket 后端，不测量硬件实际栈余量；运行需 g++。
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'receive/main/data_relay.cpp').read_text(encoding='utf-8')
transmit = (root / 'transmit/main/data_relay.cpp').read_text(encoding='utf-8')
for text in (source, transmit):
    assert 'esp_pthread' not in text and 'previous_config' not in text
initialize = source[source.index('extern "C" bool data_relay_udp_init'):]
transmit_initialize = transmit[transmit.index('extern "C" esp_err_t data_relay_init'):]
transmit_initialize = transmit_initialize.replace('data_relay_init(void)', 'transmit_relay_init(void)')
stack_budget = next(line for line in source.splitlines() if line.startswith('constexpr size_t RELAY_IO_STACK_SIZE'))
harness = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <cstdio>
using esp_err_t=int;
constexpr int ESP_OK=0,AF_INET=2;
#define ESP_LOGI(...) ((void)0)
struct Started {std::string name;size_t stack_size;};
static std::vector<Started> started;
static int active_fd=-1,next_fd=70,opened;
static bool fail_socket=false;
struct in_addr {uint32_t s_addr;};
static int inet_pton(int,const char *text,in_addr *out){out->s_addr=1;return std::string(text)=="bad"?0:1;}
struct SafeThread {
 bool running=false;
 bool isRunning(){return running;}
 void stop(bool wait){assert(wait);running=false;}
 template<class... Args> void set_callback(Args...){assert(!running);}
 void start(const char *name,bool wait=true,size_t stack_size=0){
  assert(!running && wait);running=true;started.push_back({name,stack_size});
 }
};
static SafeThread cdc_receive_thread,udp_receive_thread,cdc_send_thread;
static SafeThread hid_receive_thread,event_thread,uart_receive_thread,uart_send_thread;
static bool any_io_running(){return cdc_receive_thread.running||udp_receive_thread.running||cdc_send_thread.running;}
static int close(int fd){assert(!any_io_running());assert(fd==active_fd);active_fd=-1;return 0;}
static int udp_init(in_addr,uint16_t){assert(active_fd==-1);++opened;return fail_socket?-1:(active_fd=++next_fd);}
static void cdc_receive_task(int,in_addr,uint16_t){}
static void udp_receive_task(int){}
static void cdc_send_task(){}
static void hid_receive_task(){}
static void event_task(){}
static void uart_receive_task(){}
static void uart_send_task(){}
''' + stack_budget + '\n' + initialize + '\n' + transmit_initialize + r'''
static void check_io(){
 assert(started.size()==3 && any_io_running());
 const char *names[]={"udp_receive","cdc_receive","cdc_send"};
 for(size_t i=0;i<3;++i){assert(started[i].name==names[i]);assert(started[i].stack_size==6144);}
}
int main(){
 // 参数无效时不创建 socket，也不启动线程。
 assert(!data_relay_udp_init(nullptr,8244,"192.168.4.2",9001));
 assert(!data_relay_udp_init("bad",8244,"192.168.4.2",9001));
 assert(!data_relay_udp_init("0.0.0.0",0,"192.168.4.2",9001));
 assert(opened==0 && started.empty());
 assert(data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));check_io();
 // 重复初始化先停线程，再关闭旧 socket，重新传入同一栈预算。
 started.clear();
 assert(data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));check_io();
 started.clear();fail_socket=true;
 assert(!data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));
 assert(!any_io_running() && active_fd==-1 && started.empty());
 // HID 保持默认属性，事件线程显式使用 8192 字节；重复初始化仍应先停止。
 for(int i=0;i<2;++i){
  started.clear();data_relay_init();assert(started.size()==2);
  assert(started[0].name=="hid_receive" && started[0].stack_size==0);
  assert(started[1].name=="receiver_event" && started[1].stack_size==8192);
 }
 // 发送端三个中继线程使用 5120 字节，重复调用不会重新启动。
 started.clear();assert(transmit_relay_init()==ESP_OK);assert(started.size()==3);
 const char *names[]={"uart_receive","udp_receive","uart_send"};
 for(size_t i=0;i<3;++i){assert(started[i].name==names[i]);assert(started[i].stack_size==5120);}
 assert(transmit_relay_init()==ESP_OK && started.size()==3);
 puts("PASS: direct start stack arguments, default HID stack, restart, socket cleanup, transmit idempotence");
}
'''
with tempfile.TemporaryDirectory(prefix='relay-thread-stack-') as directory:
    temp = Path(directory)
    test = temp / 'test.cpp'
    test.write_text(harness, encoding='utf-8')
    binary = temp / 'test'
    subprocess.run(['g++', '-std=c++17', str(test), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
