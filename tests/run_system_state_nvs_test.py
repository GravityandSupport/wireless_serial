"""使用受控 NVS 后端检查独立配置缓存；--syntax-only 仅做语法检查，需 gcc。
主机后端不替代硬件掉电、Flash 和 FreeRTOS 并发验证。
"""
from pathlib import Path
import os
import sys
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
compiler = shutil.which('gcc')
if compiler is None:
    bundled = Path('C:/Qt/Qt5.14.2/Tools/mingw730_64/bin/gcc.exe')
    if bundled.exists():
        compiler = str(bundled)
if compiler is None:
    raise SystemExit('需要 gcc，请添加到 PATH')
env = dict(os.environ)
env['PATH'] = str(Path(compiler).parent) + os.pathsep + env.get('PATH', '')
headers = {
    'esp_err.h': r'''
#pragma once
#include <assert.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_INVALID_ARG 2
#define ESP_ERR_INVALID_STATE 3
#define ESP_ERR_INVALID_SIZE 6
#define ESP_ERROR_CHECK(x) assert((x)==ESP_OK)
''',
    'nimble/ble.h': r'''
#pragma once
#include <stdint.h>
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
''',
    'host/ble_hs.h': '#define BLE_HS_CONN_HANDLE_NONE 65535\n',
    'freertos/FreeRTOS.h': '#pragma once\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffU\n',
    'freertos/semphr.h': r'''
#pragma once
typedef struct Mutex {int locked;} StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *);
int xSemaphoreTake(SemaphoreHandle_t, unsigned);
int xSemaphoreGive(SemaphoreHandle_t);
''',
    'nvs.h': r'''
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef unsigned nvs_handle_t;
typedef enum {NVS_READONLY, NVS_READWRITE} nvs_open_mode_t;
#define NVS_KEY_NAME_MAX_SIZE 16
#define ESP_ERR_NVS_NOT_FOUND 4
#define ESP_ERR_NVS_INVALID_LENGTH 5
esp_err_t nvs_open(const char *, nvs_open_mode_t, nvs_handle_t *);
void nvs_close(nvs_handle_t);
esp_err_t nvs_commit(nvs_handle_t);
esp_err_t nvs_erase_key(nvs_handle_t, const char *);
esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t);
esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *);
esp_err_t nvs_set_str(nvs_handle_t, const char *, const char *);
esp_err_t nvs_get_str(nvs_handle_t, const char *, char *, size_t *);
#define DECLARE_SCALAR(suffix, type) esp_err_t nvs_set_##suffix(nvs_handle_t, const char *, type); esp_err_t nvs_get_##suffix(nvs_handle_t, const char *, type *);
DECLARE_SCALAR(u8, uint8_t)
DECLARE_SCALAR(u16, uint16_t)
DECLARE_SCALAR(u32, uint32_t)
''',
}
harness = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "system_state.h"
#include "nvs_config.h"
#include "nvs.h"
#include "freertos/semphr.h"
static struct Mutex *state_lock;
static int create_calls, fail_create, open_calls, commits;
static int open_error, set_error, commit_error, get_error;
static int stored, short_read, get_calls, closes;
static size_t stored_size;
static unsigned char bytes[512];
static char stored_key[16];
static const ble_addr_t historical_address = {1,{1,2,3,4,5,6}};
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage) {
    if (++create_calls==fail_create) return NULL;
    assert(storage);storage->locked=0;state_lock=storage;
    return storage;
}
int xSemaphoreTake(SemaphoreHandle_t m,unsigned t) { (void)t; assert(m&&!m->locked);m->locked=1;return 1; }
int xSemaphoreGive(SemaphoreHandle_t m) { assert(m&&m->locked);m->locked=0;return 1; }
esp_err_t nvs_open(const char *ns,nvs_open_mode_t mode,nvs_handle_t *out) {
    assert(strcmp(ns,"system_state")==0&&mode==NVS_READWRITE);++open_calls;
    if (open_error) return open_error;
    *out=7;return ESP_OK;
}
/* NVS 直读、配置写入与提交均由独立的配置锁保护，包括初始化加载。 */
static void check_flash(nvs_handle_t h) { assert(h==7&&state_lock&&state_lock->locked); }
void nvs_close(nvs_handle_t h) {assert(h==7);++closes;}
esp_err_t nvs_commit(nvs_handle_t h) {check_flash(h);++commits;return commit_error;}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *key,const void *p,size_t n) {
    check_flash(h);if(set_error)return set_error;
    assert(n<=sizeof(bytes));memcpy(bytes,p,n);strcpy(stored_key,key);stored_size=n;stored=1;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *key,void *p,size_t *n) {
    check_flash(h);++get_calls;if(get_error)return get_error;
    /* 独立保存历史地址，验证启动加载而非仅验证运行期间缓存。 */
    if(!strcmp(key,"ble_mac")) {
        if(!p){*n=sizeof(historical_address);return ESP_OK;}
        assert(*n>=sizeof(historical_address));
        memcpy(p,&historical_address,sizeof(historical_address));*n=sizeof(historical_address);return ESP_OK;
    }
    if(!stored||strcmp(key,stored_key))return ESP_ERR_NVS_NOT_FOUND;
    if(!p){*n=stored_size;return ESP_OK;}
    assert(*n>=stored_size);memcpy(p,bytes,stored_size);*n=stored_size-short_read;return ESP_OK;
}
int main(void) {
    uint32_t baud = 9600, output = 0;
    assert(NVS_CONFIG_READ(baud_rate, &output, sizeof(output))==ESP_ERR_INVALID_STATE);
    assert(NVS_CONFIG_READ_NVS(baud_rate, &output, sizeof(output))==ESP_ERR_INVALID_STATE);
    assert(system_state_init()==ESP_OK);
    system_state_lock();system_state_unlock();
    fail_create=2;assert(nvs_config_init()==ESP_ERR_NO_MEM);
    fail_create=0;open_error=19;assert(nvs_config_init()==19);
    open_error=0;get_error=23;assert(nvs_config_init()==23&&closes==1);
    get_error=0;
    stored=1;strcpy(stored_key,"baud_rate");stored_size=1;
    assert(nvs_config_init()==ESP_ERR_NVS_INVALID_LENGTH&&closes==2);
    stored_size=sizeof(baud);memcpy(bytes,&baud,sizeof(baud));short_read=1;
    assert(nvs_config_init()==ESP_ERR_NVS_INVALID_LENGTH&&closes==3);short_read=0;
    assert(nvs_config_init()==ESP_OK);
    int opens=open_calls, reads=get_calls;
    assert(nvs_config_init()==ESP_OK&&open_calls==opens&&get_calls==reads);
    assert(NVS_CONFIG_READ(baud_rate,&output,sizeof(output))==ESP_OK&&output==9600);
    ble_addr_t address={0};
    assert(NVS_CONFIG_READ(ble_mac,&address,sizeof(address))==ESP_OK);
    assert(!memcmp(&address,&historical_address,sizeof(address)));
    uint8_t bits=0;
    assert(NVS_CONFIG_READ(data_bits,&bits,sizeof(bits))==ESP_OK&&bits==8);
    assert(NVS_CONFIG_READ(baud_rate,&output,1)==ESP_ERR_INVALID_SIZE);
    assert(NVS_CONFIG_WRITE(baud_rate,&baud,1)==ESP_ERR_INVALID_SIZE);
    assert(nvs_config_read_field(NULL,0,sizeof(output),&output,sizeof(output))==ESP_ERR_INVALID_ARG);
    assert(nvs_config_write_field(NULL,0,sizeof(baud),&baud,sizeof(baud))==ESP_ERR_INVALID_ARG);
    assert(NVS_CONFIG_READ(baud_rate,NULL,sizeof(output))==ESP_ERR_INVALID_ARG);
    assert(NVS_CONFIG_WRITE(baud_rate,NULL,sizeof(baud))==ESP_ERR_INVALID_ARG);
    baud=115200;set_error=24;int before=commits;
    assert(NVS_CONFIG_WRITE(baud_rate,&baud,sizeof(baud))==24&&commits==before);set_error=0;
    commit_error=25;assert(NVS_CONFIG_WRITE(baud_rate,&baud,sizeof(baud))==25);commit_error=0;
    assert(NVS_CONFIG_READ(baud_rate,&output,sizeof(output))==ESP_OK&&output==9600);
    assert(NVS_CONFIG_WRITE(baud_rate,&baud,sizeof(baud))==ESP_OK);
    assert(NVS_CONFIG_READ(baud_rate,&output,sizeof(output))==ESP_OK&&output==baud);
    char ssid[WIFI_SSID_MAX+1]="hello", received[WIFI_SSID_MAX+1];
    assert(NVS_CONFIG_WRITE(ssid,ssid,sizeof(ssid))==ESP_OK);
    assert(NVS_CONFIG_READ(ssid,received,sizeof(received))==ESP_OK&&!strcmp(received,ssid));
    bool custom=true;
    assert(NVS_CONFIG_WRITE(use_custom_wifi_credentials,&custom,sizeof(custom))==ESP_OK);
    assert(!strcmp(stored_key,"D8pOCEIHod"));custom=false;
    assert(NVS_CONFIG_READ(use_custom_wifi_credentials,&custom,sizeof(custom))==ESP_OK&&custom);
    /* 直接调用底层接口构造 14/15/16 字节边界，验证键生成规则。 */
    assert(nvs_config_write_field("abcdefghijklmn", offsetof(nvs_config_t, baud_rate),
                                  sizeof(baud), &baud, sizeof(baud))==ESP_OK);
    assert(!strcmp(stored_key,"abcdefghijklmn"));
    assert(nvs_config_write_field("abcdefghijklmno", offsetof(nvs_config_t, baud_rate),
                                  sizeof(baud), &baud, sizeof(baud))==ESP_OK);
    assert(!strcmp(stored_key,"0oYbPbhUwB"));
    assert(nvs_config_write_field("abcdefghijklmnop", offsetof(nvs_config_t, baud_rate),
                                  sizeof(baud), &baud, sizeof(baud))==ESP_OK);
    assert(!strcmp(stored_key,"tmCvD92B09"));
    assert(get_calls==reads);
    /* 模拟存储内容变化，直读必须取得 NVS 的新值，不能读取或刷新 RAM 快照。 */
    uint32_t flash_baud = 4800;
    strcpy(stored_key,"baud_rate");stored_size=sizeof(flash_baud);
    memcpy(bytes,&flash_baud,sizeof(flash_baud));
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,sizeof(output))==ESP_OK&&output==flash_baud);
    assert(NVS_CONFIG_READ(baud_rate,&output,sizeof(output))==ESP_OK&&output==baud);
    int before_reads=get_calls;
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,1)==ESP_ERR_INVALID_SIZE);
    assert(NVS_CONFIG_READ_NVS(baud_rate,NULL,sizeof(output))==ESP_ERR_INVALID_ARG);
    assert(get_calls==before_reads);
    assert(nvs_config_read_nvs_field("baud_rate",sizeof(nvs_config_t),sizeof(output),
                                      &output,sizeof(output))==ESP_ERR_INVALID_ARG);
    output=123;stored_size=1;
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,sizeof(output))==ESP_ERR_NVS_INVALID_LENGTH&&output==123);
    stored_size=sizeof(flash_baud);short_read=1;
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,sizeof(output))==ESP_ERR_NVS_INVALID_LENGTH&&output==123);
    short_read=0;get_error=23;
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,sizeof(output))==23&&output==123);
    get_error=0;stored=0;
    assert(NVS_CONFIG_READ_NVS(baud_rate,&output,sizeof(output))==ESP_ERR_NVS_NOT_FOUND&&output==123);
    /* 长成员名的直读也必须复用同一套哈希键规则。 */
    stored=1;stored_size=sizeof(custom);custom=true;memcpy(bytes,&custom,sizeof(custom));
    strcpy(stored_key,"D8pOCEIHod");custom=false;
    assert(NVS_CONFIG_READ_NVS(use_custom_wifi_credentials,&custom,sizeof(custom))==ESP_OK&&custom);
    puts("PASS: 配置初始化、错误回收、缓存读写、长度校验及提交失败处理");
}

'''
with tempfile.TemporaryDirectory(prefix='state-nvs-') as directory:
    temp = Path(directory)
    for name, contents in headers.items():
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents, encoding='utf-8')
    test = temp / 'test.c'
    test.write_text(harness, encoding='utf-8')
    binary = temp / ('test.exe' if os.name == 'nt' else 'test')
    syntax_only = '--syntax-only' in sys.argv[1:]
    subprocess.run([compiler, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-I'+str(temp),
                    '-I'+str(root/'receive/main'), str(test),
                    str(root/'receive/main/system_state.c'),
                    str(root/'receive/main/nvs_config.c'),
                    *(['-fsyntax-only'] if syntax_only else ['-o', str(binary)])],
                   check=True, env=env)
    if syntax_only:
        print('PASS: C 源码及接口语法检查通过，未链接或运行测试程序')
        cpp = shutil.which('g++')
        if cpp is None:
            raise SystemExit('需要 g++ 检查 C++ 调用接口')
        subprocess.run([cpp, '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-fsyntax-only', '-x', 'c++', '-I'+str(temp),
                        '-I'+str(root/'receive/main'), str(test)], check=True, env=env)
        print('PASS: C++ 调用接口语法检查通过')
    else:
        subprocess.run([str(binary)], check=True, timeout=10, env=env)

