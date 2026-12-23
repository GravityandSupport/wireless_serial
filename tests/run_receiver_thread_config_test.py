"""主机回归：提取真实中继初始化，检查栈预算、原生任务名、配置恢复和失败回收。

使用受控线程/socket 后端，不测量硬件实际栈余量；运行需 g++。
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'receive/main/data_relay.cpp').read_text(encoding='utf-8')
initialize = source[source.index('extern "C" bool data_relay_udp_init'):source.index('extern "C" void data_relay_init')]
stack_budget = next(line for line in source.splitlines() if line.startswith('constexpr size_t RELAY_IO_STACK_SIZE'))
harness = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <cstdio>
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_NOT_FOUND=1,ESP_FAIL=2,AF_INET=2;
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
struct esp_pthread_cfg_t {size_t stack_size;int priority;int pin_to_core;bool inherit_cfg;const char *thread_name;};
static esp_pthread_cfg_t caller{3072,5,-1,false,"caller"},current=caller;
static int get_result,set_calls,fail_set_at,active_fd=-1,next_fd=70,opened;
static std::vector<esp_pthread_cfg_t> started;
static std::vector<std::string> logical_names;
static int esp_pthread_get_cfg(esp_pthread_cfg_t *out){if(get_result==ESP_OK)*out=current;return get_result;}
static esp_pthread_cfg_t esp_pthread_get_default_config(){return caller;}
static int esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg){if(++set_calls==fail_set_at)return ESP_FAIL;current=*cfg;return ESP_OK;}
struct in_addr {uint32_t s_addr;};
static int inet_pton(int,const char *text,in_addr *out){out->s_addr=1;return std::string(text)=="bad"?0:1;}
struct SafeThread {
 bool running=false;
 void stop(bool){running=false;}
 template<class... Args> void set_callback(Args...){}
 void start(const char *name){assert(!running);running=true;started.push_back(current);logical_names.emplace_back(name);}
};
static SafeThread cdc_receive_thread,udp_receive_thread,cdc_send_thread;
static bool any_running(){return cdc_receive_thread.running||udp_receive_thread.running||cdc_send_thread.running;}
static int close(int fd){assert(!any_running());assert(fd==active_fd);active_fd=-1;return 0;}
static int udp_init(in_addr,uint16_t){assert(active_fd==-1);++opened;return active_fd=++next_fd;}
static void cdc_receive_task(int,in_addr,uint16_t){}
static void udp_receive_task(int){}
static void cdc_send_task(){}
''' + stack_budget + '\n' + initialize + r'''
static void reset_faults(){get_result=ESP_OK;set_calls=0;fail_set_at=0;started.clear();logical_names.clear();}
static void check_started(size_t expected_stack){
 assert(started.size()==3 && any_running());
 const char *names[]={"receiver_udp","receiver_cdc_rx","receiver_cdc_tx"};
 for(size_t i=0;i<3;++i){
  assert(started[i].stack_size==expected_stack);
  assert(std::string(started[i].thread_name)==names[i]);
  assert(started[i].priority==caller.priority && started[i].pin_to_core==caller.pin_to_core);
  assert(started[i].inherit_cfg==caller.inherit_cfg);
 }
 assert(current.stack_size==caller.stack_size && current.priority==caller.priority);
 assert(current.pin_to_core==caller.pin_to_core && current.inherit_cfg==caller.inherit_cfg);
 assert(std::string(current.thread_name)==caller.thread_name);
}
int main(){
 // 调用方未配置 pthread 时采用默认配置，但仅创建的三条 I/O 线程提高栈预算。
 reset_faults();get_result=ESP_ERR_NOT_FOUND;
 assert(data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));check_started(6144);
 // 已有更大栈、优先级和亲和性不得被缩小或重置。
 caller={12288,8,1,true,"large_caller"};current=caller;reset_faults();
 assert(data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));check_started(12288);
 // 每一步设置失败（含最终恢复失败）都要停止本轮线程，再关闭共用 socket。
 for(int fail=1;fail<=4;++fail){
  reset_faults();current=caller;fail_set_at=fail;
  assert(!data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));
  assert(!any_running() && active_fd==-1);
  if(fail<4)assert(std::string(current.thread_name)==caller.thread_name);
 }
 // 读取配置失败或参数无效，不能开始创建 socket 或线程。
 reset_faults();get_result=ESP_FAIL;int before=opened;
 assert(!data_relay_udp_init("0.0.0.0",8244,"192.168.4.2",9001));assert(opened==before && started.empty());
 reset_faults();assert(!data_relay_udp_init("0.0.0.0",0,"192.168.4.2",9001));assert(opened==before);
 puts("PASS: per-thread stack/name, larger-stack preservation, caller configuration restore, setup failure cleanup");
}
'''
with tempfile.TemporaryDirectory(prefix='receiver-thread-config-') as directory:
    temp = Path(directory)
    test = temp / 'test.cpp'
    test.write_text(harness, encoding='utf-8')
    binary = temp / 'test'
    subprocess.run(['g++', '-std=c++17', str(test), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
