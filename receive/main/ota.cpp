#include "ota.h"
#include <chrono>
#include <vector>
#include "ThreadSafeBoundedQueue.h"
#include "safe_thread.h"
#include "esp_ota_ops.h"
#include "system_state.h"

extern "C" {
#include "receiver_usb.h"
}

namespace {
using Packet = std::vector<uint8_t>;
using PacketQueue = ThreadSafeBoundedQueue<Packet>;
constexpr size_t OTA_CDC_QUEUE_CAPACITY = 10;
constexpr size_t OTA_WRITE_QUEUE_CAPACITY = 50;
static PacketQueue cdc_queue(OTA_CDC_QUEUE_CAPACITY, PacketQueue::FullPolicy::Drop);
static PacketQueue write_queue(OTA_WRITE_QUEUE_CAPACITY, PacketQueue::FullPolicy::Drop);

SafeThread cdc_receive_thread;
SafeThread write_thread;

uint32_t written_size = 0;

esp_ota_handle_t write_handle = 0;
const esp_partition_t *partition = nullptr;

void set_ota_state(bool in_progress)
{
    system_state_lock();
    system_state_get()->ota_in_progress = in_progress;
    system_state_unlock();
}

void interrupt_ota()
{
    // 先清除系统标志，再关闭队列唤醒阻塞 push；非阻塞请求停止，不能等待当前线程自身。
    set_ota_state(false);
    cdc_queue.close();
    write_queue.close();
    cdc_receive_thread.stop(false);
    write_thread.stop(false);
    receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_FAILED, nullptr, 0);
    // 写入线程退出时释放句柄，不能在另一线程仍调用 esp_ota_write 时提前 abort。
}

void abort_partition()
{
    if (write_handle) {
        esp_ota_abort(write_handle);
        write_handle = 0;
    }
}

void cdc_receive_task()
{
    uint16_t timeout_count = 0;
    Packet packet;
    // 正常结束时保留尾包；错误中断则立即退出，不再把未确认的数据交给分区线程。
    while (cdc_receive_thread.isRunning() || !cdc_queue.empty()) {
        if (!cdc_queue.timed_pop(packet, 20)) {
            if (++timeout_count >= 500) {
                interrupt_ota();
                break;
            }
            continue;
        }
        timeout_count = 0;

        if (!write_queue.push(std::move(packet), UINT64_MAX)) {
            interrupt_ota();
            break;
        }

        receiver_usb_ota_pack_status_report(RECEIVER_HID_OTA_RECEIVED);
    }
}

void partition_write_task()
{
    Packet packet;
    // 正常停止必须同时满足停止请求和队列为空，不能丢弃已经确认的待写入数据。
    while (write_thread.isRunning() || !write_queue.empty()) {
        if (!write_queue.timed_pop(packet, 20)) {
            continue;
        }
        if (packet.size() > partition->size - written_size) {
            interrupt_ota();
            break;
        }
        const esp_err_t result = esp_ota_write(write_handle, packet.data(), packet.size());
        if (result != ESP_OK) {
            interrupt_ota();
            break;
        }
        written_size += packet.size();
    }
}
}

extern "C" esp_err_t ota_start(void)
{
    if (ota_is_active()) {
        return ESP_ERR_INVALID_STATE;
    }
    // 中断使用非阻塞停止，重新开始前必须在控制线程等待旧线程彻底退出。
    cdc_queue.close();
    write_queue.close();
    cdc_receive_thread.stop(true);
    write_thread.stop(true);
    abort_partition();

    written_size = 0;
    write_handle = 0;

    // 分区准备在开始函数内同步完成，不使用额外准备标志或等待锁。
    partition = esp_ota_get_next_update_partition(nullptr);
    const esp_err_t result = partition == nullptr ? ESP_ERR_NOT_FOUND :
        esp_ota_begin(partition, OTA_SIZE_UNKNOWN, &write_handle);
    if (result != ESP_OK) {
        write_handle = 0; // begin 失败没有可供本模块释放的有效句柄。
        interrupt_ota();
        return result;
    }

    cdc_queue.open();
    write_queue.open();
    write_thread.set_callback(partition_write_task);
    write_thread.start("ota_write");
    cdc_receive_thread.set_callback(cdc_receive_task);
    cdc_receive_thread.start("ota_cdc_receive");
    return ESP_OK;
}

extern "C" void ota_abort(void)
{
    interrupt_ota();
}

extern "C" bool ota_push(const uint8_t *data, size_t length)
{
    if (!ota_is_active() || data == nullptr || length == 0 || length > OTA_PACKET_SIZE) {
        return false;
    }
    // USB 回调不等待空间；拒绝的新数据不覆盖旧数据，也不作为普通中继数据发送。
    return cdc_queue.push(Packet(data, data + length), 0);
}

extern "C" esp_err_t ota_finish(uint32_t image_size)
{
    system_state_lock();
    const bool ota_in_progress = system_state_get()->ota_in_progress;
    system_state_unlock();
    if (!ota_in_progress) {
        return ESP_ERR_INVALID_STATE;
    }

    cdc_receive_thread.stop(true);
    write_thread.stop(true);

    if (image_size == 0 || written_size != image_size) {
        abort_partition();
        set_ota_state(false);
        return ESP_ERR_INVALID_SIZE;
    }
    // 长度检查失败必须直接返回，不能被 end 的成功结果覆盖，更不能切换启动分区。
    esp_err_t result = esp_ota_end(write_handle);
    write_handle = 0; // end 无论成功与否都会释放句柄，不能再次 abort。
    if (result == ESP_OK) {
        result = esp_ota_set_boot_partition(partition);
    }
    set_ota_state(false);
    return result;
}

extern "C" bool ota_is_active(void)
{
    return cdc_receive_thread.isRunning() || write_thread.isRunning();
}
