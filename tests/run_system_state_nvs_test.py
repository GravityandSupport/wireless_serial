"""编译真实状态源码，使用受控原生 NVS 后端验证字段宏及静态互斥量；需 gcc。
主机后端不替代硬件掉电、Flash 和 FreeRTOS 并发验证。
"""
from pathlib import Path
import os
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
#include "freertos/semphr.h"
static struct Mutex *state_lock;
static int create_calls, fail_create, open_calls, commits;
static int open_error, set_error, commit_error, get_error;
static int stored, short_read;
static size_t stored_size;
static unsigned char bytes[512];
static char stored_key[16];
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage) {
    if (++create_calls==fail_create) return NULL;
    assert(storage&&state_lock==NULL);storage->locked=0;state_lock=storage;
    return storage;
}
int xSemaphoreTake(SemaphoreHandle_t m,unsigned t) { (void)t; assert(m&&!m->locked);m->locked=1;return 1; }
int xSemaphoreGive(SemaphoreHandle_t m) { assert(m&&m->locked);m->locked=0;return 1; }
esp_err_t nvs_open(const char *ns,nvs_open_mode_t mode,nvs_handle_t *out) {
    assert(strcmp(ns,"system_state")==0&&mode==NVS_READWRITE);++open_calls;
    if (open_error) return open_error;
    *out=7;return ESP_OK;
}
/* 每次原生 NVS 读写及提交都必须由同一把静态状态锁保护。 */
static void check_flash(nvs_handle_t h) { assert(h==7&&state_lock&&state_lock->locked); }
void nvs_close(nvs_handle_t h) {(void)h; assert(0);}
esp_err_t nvs_commit(nvs_handle_t h) {check_flash(h);++commits;return commit_error;}
esp_err_t nvs_set_blob(nvs_handle_t h,const char *key,const void *p,size_t n) {
    check_flash(h);if(set_error)return set_error;
    assert(n<=sizeof(bytes));memcpy(bytes,p,n);strcpy(stored_key,key);stored_size=n;stored=1;return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h,const char *key,void *p,size_t *n) {
    check_flash(h);if(get_error)return get_error;
    if(!stored||strcmp(key,stored_key))return ESP_ERR_NVS_NOT_FOUND;
    if(!p){*n=stored_size;return ESP_OK;}
    assert(*n>=stored_size);memcpy(p,bytes,stored_size);*n=stored_size-short_read;return ESP_OK;
}
int main(void) {
    assert(system_state_nvs_get_handle()==0);
    assert(SYSTEM_STATE_NVS_READ(baud_rate)==ESP_ERR_INVALID_STATE);
    fail_create=1;assert(system_state_init()==ESP_ERR_NO_MEM&&state_lock==NULL&&open_calls==0);
    fail_create=0;open_error=19;assert(system_state_init()==19&&state_lock!=NULL);
    assert(system_state_nvs_get_handle()==0&&create_calls==2);
    open_error=0;assert(system_state_init()==ESP_OK&&create_calls==2);
    int opens=open_calls;assert(system_state_init()==ESP_OK&&open_calls==opens&&create_calls==2);
    assert(system_state_nvs_get_handle()==7);
    system_state_t *s=system_state_get();s->baud_rate=115200;
    assert(SYSTEM_STATE_NVS_READ(baud_rate)==ESP_ERR_NVS_NOT_FOUND&&s->baud_rate==115200);
    assert(SYSTEM_STATE_NVS_WRITE(baud_rate)==ESP_OK&&commits==1);
    s->baud_rate=9600;assert(SYSTEM_STATE_NVS_READ(baud_rate)==ESP_OK&&s->baud_rate==115200);
    stored_size=1;s->baud_rate=9600;
    assert(SYSTEM_STATE_NVS_READ(baud_rate)==ESP_ERR_NVS_INVALID_LENGTH&&s->baud_rate==9600);
    stored_size=sizeof(s->baud_rate);short_read=1;
    assert(SYSTEM_STATE_NVS_READ(baud_rate)==ESP_ERR_NVS_INVALID_LENGTH&&s->baud_rate==9600);short_read=0;
    get_error=23;assert(SYSTEM_STATE_NVS_READ(baud_rate)==23&&s->baud_rate==9600);get_error=0;
    set_error=24;int before=commits;assert(SYSTEM_STATE_NVS_WRITE(baud_rate)==24&&commits==before);set_error=0;
    commit_error=25;assert(SYSTEM_STATE_NVS_WRITE(baud_rate)==25);commit_error=0;
    strcpy(s->ssid,"hello");assert(SYSTEM_STATE_NVS_WRITE(ssid)==ESP_OK);
    strcpy(s->ssid,"changed");assert(SYSTEM_STATE_NVS_READ(ssid)==ESP_OK&&!strcmp(s->ssid,"hello"));
    s->use_custom_wifi_credentials=true;
    assert(SYSTEM_STATE_NVS_WRITE(use_custom_wifi_credentials)==ESP_ERR_INVALID_ARG);
    assert(SYSTEM_STATE_NVS_WRITE_KEY(use_custom_wifi_credentials,"custom_wifi")==ESP_OK);
    s->use_custom_wifi_credentials=false;
    assert(SYSTEM_STATE_NVS_READ_KEY(use_custom_wifi_credentials,"custom_wifi")==ESP_OK&&s->use_custom_wifi_credentials);
    assert(system_state_nvs_write_field("bad",sizeof(*s),1)==ESP_ERR_INVALID_ARG);
    assert(system_state_nvs_write_field("bad",1,(size_t)-1)==ESP_ERR_INVALID_ARG);
    system_state_lock();system_state_unlock();
    puts("PASS: static mutex reuse, init retries/idempotence, field blobs, short reads, defaults, locked NVS operations, commit errors, key limits");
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
    subprocess.run([compiler, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-I'+str(temp),
                    '-I'+str(root/'receive/main'), str(test),
                    str(root/'receive/main/system_state.c'), '-o', str(binary)],
                   check=True, env=env)
    subprocess.run([str(binary)], check=True, timeout=10, env=env)

