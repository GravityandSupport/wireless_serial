"""主机回归：提取真实 BLE 写入解析、UART 编码转换及配置执行逻辑，模拟驱动和队列。

运行 python3 tests/run_uart_config_test.py，需要 g++；不替代硬件波形、RTOS 调度及并发压力验证。
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
uart = (root / 'transmit/main/transmit_uart.c').read_text(encoding='utf-8')
config = (root / 'transmit/main/transmit_config.c').read_text(encoding='utf-8')
worker = uart[uart.index('static esp_err_t uart_apply_settings'):uart.index('static void uart_receive_task')]
helpers = config[config.index('static bool ble_config_frame_valid'):config.index('uint16_t transmit_config_handle;')]
access = config[config.index('int transmit_config_access('):]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>
#include <cstdio>
#include "receiver_def.h"
using esp_err_t=int;
constexpr int ESP_OK=0, ESP_FAIL=-1, ESP_ERR_INVALID_ARG=1, ESP_ERR_NOT_SUPPORTED=2;
constexpr int ESP_ERR_INVALID_STATE=3, ESP_ERR_TIMEOUT=4, ESP_ERR_NO_MEM=5;
constexpr int BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN=13, BLE_ATT_ERR_UNLIKELY=14;
constexpr int BLE_ATT_ERR_VALUE_NOT_ALLOWED=19, BLE_ATT_ERR_INSUFFICIENT_RES=17;
constexpr int BLE_GATT_ACCESS_OP_READ_CHR=1, BLE_GATT_ACCESS_OP_WRITE_CHR=2;
constexpr int DATA_UART=1, UART_BITRATE_MAX=5000000, UART_CLKDIV_V=0xfffff;
constexpr int pdTRUE=1, portMAX_DELAY=-1;
#define pdMS_TO_TICKS(x) (x)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
enum uart_word_length_t {UART_DATA_5_BITS,UART_DATA_6_BITS,UART_DATA_7_BITS,UART_DATA_8_BITS};
enum uart_stop_bits_t {UART_STOP_BITS_1=1,UART_STOP_BITS_1_5=2,UART_STOP_BITS_2=3};
enum uart_parity_t {UART_PARITY_DISABLE=0,UART_PARITY_EVEN=2,UART_PARITY_ODD=3};
constexpr int UART_HW_FLOWCTRL_DISABLE=0, UART_SCLK_DEFAULT=1;
struct uart_config_t {int baud_rate;uart_word_length_t data_bits;uart_parity_t parity;uart_stop_bits_t stop_bits;int flow_ctrl;int source_clk;};
using QueueHandle_t=void*;
static int tx_lock,rx_lock,uart_fd=3;
static QueueHandle_t config_queue=(void*)1;
static uart_config_t active_config={115200,UART_DATA_8_BITS,UART_PARITY_DISABLE,UART_STOP_BITS_1,0,1};
static uart_config_t hardware=active_config;
static std::deque<uart_config_t> requests;
static int setter_calls,fail_at,wait_result;
static bool waited,copy_fail;
static const char *esp_err_to_name(int){return "mock";}
static void _lock_acquire(int *lock){assert(!*lock);*lock=1;}
static void _lock_release(int *lock){assert(*lock);*lock=0;}
static int uart_wait_tx_done(int,int){assert(tx_lock && !rx_lock);waited=true;return wait_result;}
static int before_setter(){assert(tx_lock && rx_lock && waited);return ++setter_calls==fail_at?ESP_FAIL:ESP_OK;}
static int uart_set_word_length(int,uart_word_length_t v){int e=before_setter();if(!e)hardware.data_bits=v;return e;}
static int uart_set_stop_bits(int,uart_stop_bits_t v){int e=before_setter();if(!e)hardware.stop_bits=v;return e;}
static int uart_set_parity(int,uart_parity_t v){int e=before_setter();if(!e)hardware.parity=v;return e;}
static int uart_set_baudrate(int,int v){int e=before_setter();if(!e)hardware.baud_rate=v;return e;}
static int uart_get_sclk_freq(int,uint32_t *hz){*hz=80000000;return ESP_OK;}
static int xQueueSend(QueueHandle_t,const uart_config_t *c,int timeout){
 assert(!tx_lock && !rx_lock && timeout==0);
 if(requests.size()==4)return 0;requests.push_back(*c);return pdTRUE;
}
static int xQueueReceive(QueueHandle_t,uart_config_t *c,int){if(requests.empty())return 0;*c=requests.front();requests.pop_front();return pdTRUE;}
struct os_mbuf {std::vector<uint8_t> data;};
#define OS_MBUF_PKTLEN(om) ((om)->data.size())
struct ble_gatt_access_ctxt {int op;os_mbuf *om;};
static int ble_hs_mbuf_to_flat(os_mbuf *om,void *out,size_t size,void*){
 if(copy_fail || size<om->data.size())return -1;memcpy(out,om->data.data(),om->data.size());return 0;
}
static int os_mbuf_append(os_mbuf *om,const void *data,size_t size){
 auto p=(const uint8_t*)data;om->data.insert(om->data.end(),p,p+size);return 0;
}
static uint8_t value[BLE_CONFIG_FRAME_MAX];
static uint16_t value_length;
''' + helpers + worker + access + r'''
static bool same_config(const uart_config_t &a,const uart_config_t &b){
 return a.baud_rate==b.baud_rate && a.data_bits==b.data_bits && a.stop_bits==b.stop_bits && a.parity==b.parity;
}
static std::vector<uint8_t> make_frame(uint32_t baud,uint8_t bits,uint8_t stop,uint8_t parity){
 return {'B','L','E',BLE_CONFIG_FUNC_UART,7,(uint8_t)(baud>>24),(uint8_t)(baud>>16),(uint8_t)(baud>>8),(uint8_t)baud,bits,stop,parity};
}
static int write_frame(const std::vector<uint8_t> &frame){
 os_mbuf om{frame};ble_gatt_access_ctxt ctxt{BLE_GATT_ACCESS_OP_WRITE_CHR,&om};return transmit_config_access(0,0,&ctxt,nullptr);
}
static void apply_next(){
 assert(!requests.empty());auto c=requests.front();requests.pop_front();
 setter_calls=0;waited=false;uart_apply_requested_config(&c);assert(!tx_lock && !rx_lock);
}
int main(){
 // 回调仅入队，硬件变更只能发生在配置执行路径，先等待旧 TX 排空再切换。
 auto frame=make_frame(230400,7,2,1);
 assert(write_frame(frame)==0 && requests.size()==1 && setter_calls==0);
 assert(hardware.baud_rate==115200);
 assert(requests.front().baud_rate==230400 && requests.front().data_bits==UART_DATA_7_BITS);
 assert(requests.front().stop_bits==UART_STOP_BITS_2 && requests.front().parity==UART_PARITY_ODD);
 apply_next();assert(same_config(hardware,active_config) && hardware.baud_rate==230400);
 for(uint8_t bits=5;bits<=8;++bits)for(uint8_t stop=0;stop<=2;++stop)for(uint8_t parity=0;parity<=2;++parity){
  assert(write_frame(make_frame(115200,bits,stop,parity))==0);
  const auto c=requests.front();
  assert((int)c.data_bits==bits-5 && (int)c.stop_bits==stop+1);
  assert(c.parity==(parity==0?UART_PARITY_DISABLE:parity==1?UART_PARITY_ODD:UART_PARITY_EVEN));
  apply_next();assert(same_config(hardware,c));
 }
 for(auto invalid:std::vector<std::vector<uint8_t>>{
  make_frame(0,8,0,0),make_frame(1,8,0,0),make_frame(5000001,8,0,0),
  make_frame(115200,4,0,0),make_frame(115200,9,0,0),make_frame(115200,8,3,0),
  make_frame(115200,8,0,3),make_frame(115200,8,0,4),make_frame(115200,8,0,5)}){
  assert(write_frame(invalid)==BLE_ATT_ERR_VALUE_NOT_ALLOWED && requests.empty());
 }
 auto bad=frame;bad.pop_back();assert(write_frame(bad)!=0);
 bad=frame;bad.push_back(0);assert(write_frame(bad)!=0);
 bad=frame;bad[4]=6;bad.pop_back();assert(write_frame(bad)==BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
 bad=frame;bad[0]='X';assert(write_frame(bad)==BLE_ATT_ERR_VALUE_NOT_ALLOWED);
 copy_fail=true;assert(write_frame(frame)==BLE_ATT_ERR_UNLIKELY);copy_fail=false;
 uart_fd=-1;assert(write_frame(frame)==BLE_ATT_ERR_UNLIKELY);uart_fd=3;
 for(int i=0;i<4;++i)assert(write_frame(frame)==0);
 assert(write_frame(frame)==BLE_ATT_ERR_INSUFFICIENT_RES && requests.size()==4);requests.clear();
 // 排空超时不修改硬件；setter 逐项失败时回滚，不能长期留下部分新配置。
 auto before=hardware;
 assert(write_frame(frame)==0);wait_result=ESP_ERR_TIMEOUT;apply_next();wait_result=ESP_OK;
 assert(setter_calls==0 && same_config(hardware,before) && same_config(active_config,before));
 for(int n=1;n<=4;++n){
  fail_at=n;assert(write_frame(frame)==0);apply_next();
  assert(same_config(hardware,before) && same_config(active_config,before));
 }
 fail_at=0;assert(write_frame(frame)==0);apply_next();assert(hardware.baud_rate==230400);
 puts("PASS: actual ATT parser, CDC/IDF mapping, deferred UART apply, TX drain, rollback, malformed/range/unsupported/full-queue errors");
}
'''
with tempfile.TemporaryDirectory(prefix='uart-config-test-') as directory:
    temp = Path(directory)
    source = temp / 'test.cpp'
    source.write_text(harness, encoding='utf-8')
    binary = temp / 'test'
    subprocess.run(['g++', '-std=c++17', '-I' + str(root / 'receive/main'), str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
