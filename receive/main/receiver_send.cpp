#include "receiver_send.h"

#include <atomic>
#include <chrono>
#include <cstdint>

#include "KeyWaitQueue.h"
#include "system_state.h"
#include "host/ble_hs.h"

static KeyWaitQueue<uint16_t, uint8_t> send_result_queue;
// 原子计数避免并发调用拿到相同序号；取低 16 位，键值从 0 开始循环递增。
static std::atomic<uint32_t> next_send_key{0};
static constexpr uint32_t SEND_WAIT_MS = 300;

static int write_complete(uint16_t connection, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr, void *arg)
{
    (void)connection;
    (void)attr;
    // arg 只携带整数键；键为 0 时 arg 为 nullptr，同样有效。
    const uint16_t key = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(arg));
    // 成败均通知等待方：1 表示成功，0 表示失败，避免已知失败仍等待至超时。
    const uint8_t result = error != nullptr && error->status == 0 ? 1 : 0;
    send_result_queue.push(key, result, std::chrono::milliseconds(SEND_WAIT_MS));
    return 0;
}

extern "C" bool receiver_ble_send_data(uint16_t value_handle, const void *data, uint16_t length)
{
    const uint16_t key = static_cast<uint16_t>(next_send_key.fetch_add(1, std::memory_order_relaxed));
    if (value_handle == 0 || data == nullptr) { return false; }

    system_state_lock();
    const uint16_t connection = system_state_get()->ble_conn_handle;
    system_state_unlock();
    if (connection == BLE_HS_CONN_HANDLE_NONE) { return false; }

    const int rc = ble_gattc_write_flat(
        connection, value_handle, data, length, write_complete, reinterpret_cast<void *>(static_cast<uintptr_t>(key)));
    if (rc != 0) { return false; }

    // 回调可以先于 pop 到达；独占消费本键结果，收到失败结果立即返回 false。
    // 超时不会取消 GATT 写入；键值回绕后无法区分同键旧回调，调用方需注意此边界。
    uint8_t result = 0;
    return send_result_queue.pop(key, result, true, std::chrono::milliseconds(SEND_WAIT_MS)) && result == 1;
}
