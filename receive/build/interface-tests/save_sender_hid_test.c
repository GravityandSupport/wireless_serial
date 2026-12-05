
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#define RECEIVER_MAX_SENDERS 2
#define RECEIVER_HID_FUNC_BLE 0x2001
#define RECEIVER_HID_SUB_BLE_SCAN 1
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 2
#define ESP_OK 0
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
typedef int esp_err_t;
typedef struct { uint8_t type,val[6]; } ble_addr_t;
typedef struct { ble_addr_t address; uint32_t reports; int64_t last_verified_ms; int rssi; } receiver_sender_t;
typedef struct { receiver_sender_t senders[RECEIVER_MAX_SENDERS]; size_t sender_count; } system_state_t;
static system_state_t state;
static unsigned depth,tx_count;
static uint8_t sent[7];
static int send_rc;
static void system_state_lock(void) { assert(depth++==0); }
static void system_state_unlock(void) { assert(depth--==1); }
static system_state_t *system_state_get(void) { assert(depth==1); return &state; }
static int64_t now_ms(void) { return 123; }
static bool same_address(const ble_addr_t *a,const ble_addr_t *b) { return a->type==b->type && memcmp(a->val,b->val,6)==0; }
static esp_err_t receiver_usb_send_hid(uint16_t function,uint8_t sub,uint8_t *data,uint8_t length) {
    assert(depth==0 && function==0x2001 && sub==2 && length==7);
    assert(state.sender_count>0); memcpy(sent,data,7); ++tx_count; return send_rc;
}
static void save_sender(const receiver_sender_t *sender)
{
    int64_t verified_ms = now_ms();
    bool added = false;
    size_t index;
    system_state_lock();
    system_state_t *state = system_state_get();
    for (index = 0; index < state->sender_count; ++index) {
        if (same_address(&state->senders[index].address, &sender->address)) {
            break;
        }
    }
    if (index < RECEIVER_MAX_SENDERS) {
        added = index == state->sender_count;
        if (added) {
            ++state->sender_count;
        }
        uint32_t reports = added ? 0 : state->senders[index].reports;
        state->senders[index] = *sender;
        state->senders[index].reports = reports + 1;
        state->senders[index].last_verified_ms = verified_ms;
    }
    system_state_unlock();
    if (index == RECEIVER_MAX_SENDERS) {
        ESP_LOGW(TAG, "Sender list full; ignoring new sender");
    } else {
        ESP_LOGI(TAG, "%s sender[%u] %02x:%02x:%02x:%02x:%02x:%02x type=%u RSSI=%d",
                 added ? "Added" : "Verified", (unsigned)index,
                 sender->address.val[5], sender->address.val[4],
                 sender->address.val[3], sender->address.val[2],
                 sender->address.val[1], sender->address.val[0],
                 sender->address.type, sender->rssi);

        /* 新增和更新都已成功存储；解锁后上报，避免 USB 操作占用系统状态锁。
         * 显式序列化 addr：地址类型 1 字节 + val[0..5]（NimBLE 顺序），不发送结构体填充。
         * 上报子功能码为 02；数据长度 07 由统一发送接口填写。
         */
        uint8_t address[1 + sizeof(sender->address.val)];
        address[0] = sender->address.type;
        memcpy(address + 1, sender->address.val, sizeof(sender->address.val));
        esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE,
                                            RECEIVER_HID_SUB_BLE_DEVICE_FOUND,
                                            address, sizeof(address));
        if (rc != ESP_OK) {
            /* HID 提交失败不回滚已保存的扫描结果。 */
            ESP_LOGW(TAG, "Stored sender HID report failed; rc=%s", esp_err_to_name(rc));
        }
    }
}
int main(void) {
    receiver_sender_t sender={0}; sender.address.type=1;
    uint8_t mac[6]={0x11,0x22,0x33,0x44,0x55,0x66}; memcpy(sender.address.val,mac,6);
    save_sender(&sender); assert(state.sender_count==1 && tx_count==1 && sent[0]==1 && memcmp(sent+1,mac,6)==0 && state.senders[0].reports==1);
    sender.rssi=-42; save_sender(&sender); assert(state.sender_count==1 && tx_count==2 && state.senders[0].reports==2 && state.senders[0].rssi==-42);
    sender.address.val[0]=0x99; send_rc=1; save_sender(&sender); assert(state.sender_count==2 && tx_count==3 && state.senders[1].address.val[0]==0x99);
    sender.address.val[0]=0xaa; save_sender(&sender); assert(state.sender_count==2 && tx_count==3);
    sender.address.val[0]=0x11; save_sender(&sender); assert(state.sender_count==2 && tx_count==4 && state.senders[0].reports==3);
    assert(depth==0); puts("PASS: new/update reports, address serialization, full-list rejection, send failure preserves stored sender, unlocked USB send"); return 0;
}
