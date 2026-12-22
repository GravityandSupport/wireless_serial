"""编译真实 OTA 双线程和 USB 回调，验证两级队列、排空退出与分流，不替代硬件测试。"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = root / "receive/main"
headers = {
    "freertos/FreeRTOS.h": "#pragma once\n",
    "nimble/ble.h": "#pragma once\n#include <stdint.h>\ntypedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;\n",
    "esp_err.h": """#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 1
#define ESP_ERR_NOT_FOUND 2
#define ESP_ERR_INVALID_SIZE 3
#define ESP_ERR_INVALID_ARG 4
#define ESP_ERR_NO_MEM 5
#define ESP_ERR_TIMEOUT 6
""",
    "esp_ota_ops.h": """#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
struct esp_partition_t { uint32_t size; };
using esp_ota_handle_t = uint32_t;
#define OTA_SIZE_UNKNOWN 0xffffffff
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *);
esp_err_t esp_ota_begin(const esp_partition_t *, size_t, esp_ota_handle_t *);
esp_err_t esp_ota_write(esp_ota_handle_t, const void *, size_t);
esp_err_t esp_ota_end(esp_ota_handle_t);
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *);
esp_err_t esp_ota_abort(esp_ota_handle_t);
""",
}
harness = r'''
#include "ota.h"
#include "esp_ota_ops.h"
#include "system_state.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <vector>
#include <algorithm>
using namespace std::chrono_literals;
extern "C" bool receiver_usb_ota_pack_status_report(uint8_t);
extern "C" void run_cdc_rx(void);
static esp_partition_t partition{4096};
static bool no_partition = false;

static int begin_rc = 0, write_rc = 0, end_rc = 0, boot_rc = 0;
static int boot_calls = 0, end_calls = 0, abort_calls = 0;
static std::vector<uint8_t> flash;
static std::mutex gate;
static std::condition_variable changed;
static bool block_write = false, entered = false;
static std::thread::id write_id, receive_id;
static std::mutex replies_mutex;
static std::condition_variable replied;
static std::vector<std::vector<uint8_t>> replies;
static bool block_reply = false, reply_entered = false;
static unsigned busy_replies = 0;
static std::atomic<unsigned> callback_calls{0};
static std::vector<std::vector<uint8_t>> usb_input, relayed;
static size_t usb_offset = 0;
static system_state_t system_state = {};
static std::mutex state_mutex;
extern "C" void system_state_lock(void) { state_mutex.lock(); }
extern "C" void system_state_unlock(void) { state_mutex.unlock(); }
extern "C" system_state_t *system_state_get(void) { return &system_state; }
static bool state_is_ota() {
    std::lock_guard<std::mutex> lock(state_mutex);
    return system_state.ota_in_progress;
}

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *) {
    return no_partition ? nullptr : &partition;
}
esp_err_t esp_ota_begin(const esp_partition_t *, size_t, esp_ota_handle_t *h) {
    *h = 1;
    return begin_rc;
}
esp_err_t esp_ota_write(esp_ota_handle_t, const void *data, size_t length) {
    std::unique_lock<std::mutex> lock(gate);
    write_id = std::this_thread::get_id();
    entered = true;
    changed.notify_all();
    changed.wait(lock, [] { return !block_write; });
    if (write_rc) return write_rc;
    auto p = static_cast<const uint8_t *>(data);
    flash.insert(flash.end(), p, p + length);
    return ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t) { ++end_calls; return end_rc; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *) { ++boot_calls; return boot_rc; }
esp_err_t esp_ota_abort(esp_ota_handle_t) { ++abort_calls; return ESP_OK; }
extern "C" bool receiver_usb_send_hid(uint16_t function, uint8_t sub, uint8_t *data, uint8_t length) {
    assert(function == 0x2010);
    ++callback_calls;
    if (sub == 4) {
        assert(length == 0 && data == nullptr);
        std::lock_guard<std::mutex> lock(replies_mutex);
        replies.emplace_back();
        replied.notify_all();
        return true;
    }
    assert(sub == 3 && length == 1);
    std::unique_lock<std::mutex> lock(replies_mutex);
    receive_id = std::this_thread::get_id();
    reply_entered = true;
    replied.notify_all();
    replied.wait(lock, [&] { return !block_reply || data[0] == 1; });
    if (busy_replies) { --busy_replies; return false; }
    replies.emplace_back(data, data + length);
    replied.notify_all();
    return true;
}
extern "C" esp_err_t tinyusb_cdcacm_read(int, uint8_t *buffer, size_t capacity, size_t *size) {
    if (usb_offset == usb_input.size()) { *size = 0; return ESP_OK; }
    const auto &packet = usb_input[usb_offset++];
    assert(packet.size() <= capacity);
    std::copy(packet.begin(), packet.end(), buffer);
    *size = packet.size();
    return ESP_OK;
}
extern "C" bool data_relay_cdc_push(uint8_t *buffer, size_t size) {
    relayed.emplace_back(buffer, buffer + size); return true;
}
static void expect_reply(unsigned index, uint8_t status = 0) {
    std::unique_lock<std::mutex> lock(replies_mutex);
    assert(replied.wait_for(lock, 2s, [&] { return replies.size() > index; }));
    assert(replies[index] == std::vector<uint8_t>{status});
}
static void reset() {
    assert(!ota_is_active());
    assert(!state_is_ota());
    no_partition = false;
    begin_rc = write_rc = end_rc = boot_rc = 0;
    boot_calls = end_calls = abort_calls = 0;
    partition.size = 4096;
    flash.clear();
    entered = block_write = block_reply = reply_entered = false;
    busy_replies = 0;
    callback_calls = 0;
    replies.clear();
    usb_input.clear();
    relayed.clear();
    usb_offset = 0;
}
int main() {
    uint8_t packet[64];
    for (unsigned i = 0; i < sizeof(packet); ++i) packet[i] = i;
    assert(!ota_push(packet, 1));
    assert(ota_finish(1) == ESP_ERR_INVALID_STATE);
    no_partition = true;
    assert(ota_start() == ESP_ERR_NOT_FOUND);
    assert(!ota_is_active());
    reset();
    begin_rc = ESP_FAIL;
    assert(ota_start() == ESP_FAIL);
    assert(abort_calls == 0);
    reset();
    busy_replies = 1;
    assert(ota_start() == ESP_OK);
    assert(state_is_ota());
    assert(ota_start() == ESP_ERR_INVALID_STATE);
    // USB 回调独立分流，OTA 不依赖普通 CDC/UDP 中继线程或系统状态锁。
    usb_input = {std::vector<uint8_t>(packet, packet + 64)};
    run_cdc_rx();
    expect_reply(0);
    usb_input.push_back(std::vector<uint8_t>(packet, packet + 7));
    run_cdc_rx();
    // 不等最后一份确认就结束，也必须排空接收队列和写入队列。
    assert(ota_finish(71) == ESP_OK);
    expect_reply(1);
    assert(relayed.empty());
    assert(flash.size() == 71 && flash[63] == 63 && flash[64] == 0 && flash.back() == 6);
    assert(boot_calls == 1 && end_calls == 1 && abort_calls == 0);
    assert(write_id != receive_id && write_id != std::this_thread::get_id());
    assert(receive_id != std::this_thread::get_id());
    assert(callback_calls == 3);
    usb_input.push_back({4, 5, 6});
    run_cdc_rx();
    assert(relayed == (std::vector<std::vector<uint8_t>>{{4, 5, 6}}));
    // 连续会话无需额外代数，接收线程的局部累计长度在新线程中归零。
    assert(ota_start() == ESP_OK);
    assert(ota_push(packet, 1));
    expect_reply(2);
    assert(ota_finish(1) == ESP_OK);
    // Flash 阻塞时允许 30 个等待包，下一包必须在 OTA 接收线程中阻塞，不提前确认。
    reset();
    block_write = true;
    assert(ota_start() == ESP_OK);
    assert(ota_push(packet, 64));
    expect_reply(0);
    {
        std::unique_lock<std::mutex> lock(gate);
        assert(changed.wait_for(lock, 2s, [] { return entered; }));
    }
    for (unsigned i = 1; i <= 30; ++i) {
        assert(ota_push(packet, 64));
        expect_reply(i);
    }
    assert(ota_push(packet, 64));
    {
        std::unique_lock<std::mutex> lock(replies_mutex);
        assert(!replied.wait_for(lock, 30ms, [] { return replies.size() > 31; }));
    }
    auto finisher = std::async(std::launch::async, [] { return ota_finish(32 * 64); });
    assert(finisher.wait_for(30ms) == std::future_status::timeout);
    {
        std::lock_guard<std::mutex> lock(gate);
        block_write = false;
    }
    changed.notify_all();
    assert(finisher.wait_for(2s) == std::future_status::ready);
    assert(finisher.get() == ESP_OK);
    expect_reply(31);
    assert(flash.size() == 32 * 64);
    // 卡住确认回调后，接收队列只能再保存一包；满时立即失败且不泄漏到中继。
    reset();
    block_reply = true;
    assert(ota_start() == ESP_OK);
    assert(ota_push(packet, 64));
    {
        std::unique_lock<std::mutex> lock(replies_mutex);
        assert(replied.wait_for(lock, 2s, [] { return reply_entered; }));
    }
    assert(ota_push(packet, 64));
    auto overflow = std::async(std::launch::async, [&] { return ota_push(packet, 64); });
    assert(overflow.wait_for(100ms) == std::future_status::ready);
    assert(!overflow.get());
    usb_input = {std::vector<uint8_t>(packet, packet + 64)};
    run_cdc_rx();
    assert(relayed.empty());
    ota_abort();
    assert(!state_is_ota());
    auto failed_finish = std::async(std::launch::async, [] { return ota_finish(128); });
    // 按当前接口，两个线程已请求停止时，finish 直接返回状态错误；由下一次 start 等待回收。
    assert(failed_finish.wait_for(100ms) == std::future_status::ready);
    assert(failed_finish.get() == ESP_ERR_INVALID_STATE);
    auto resume = std::async(std::launch::async, [] { return ota_start(); });
    assert(resume.wait_for(30ms) == std::future_status::timeout);
    {
        std::lock_guard<std::mutex> lock(replies_mutex);
        block_reply = false;
    }
    replied.notify_all();
    assert(resume.wait_for(2s) == std::future_status::ready);
    assert(resume.get() == ESP_OK);
    assert(boot_calls == 0 && abort_calls == 1);
    assert(std::any_of(replies.begin(), replies.end(), [](const auto &reply) { return reply[0] == 3; }));
    assert(ota_finish(0) == ESP_ERR_INVALID_SIZE);
    // 中断不能等待仍在进行的 Flash 写入；下一轮开始须等待旧线程退出后才能复用句柄。
    reset();
    block_write = true;
    assert(ota_start() == ESP_OK);
    assert(ota_push(packet, 64));
    expect_reply(0);
    {
        std::unique_lock<std::mutex> lock(gate);
        assert(changed.wait_for(lock, 2s, [] { return entered; }));
    }
    auto aborter = std::async(std::launch::async, [] { ota_abort(); });
    assert(aborter.wait_for(100ms) == std::future_status::ready);
    aborter.get();
    assert(!state_is_ota());
    assert(abort_calls == 0);
    auto restart = std::async(std::launch::async, [] { return ota_start(); });
    assert(restart.wait_for(30ms) == std::future_status::timeout);
    {
        std::lock_guard<std::mutex> lock(gate);
        block_write = false;
    }
    changed.notify_all();
    assert(restart.wait_for(2s) == std::future_status::ready);
    assert(restart.get() == ESP_OK);
    assert(abort_calls == 1 && state_is_ota());
    assert(ota_push(packet, 1));
    assert(ota_finish(1) == ESP_OK);
    // 错误长度、分区越界、写入失败、校验失败及切换失败都不能返回成功。
    for (unsigned mode = 0; mode < 10; ++mode) {
        reset();
        if (mode == 2) partition.size = 32;
        if (mode == 3) write_rc = ESP_FAIL;
        if (mode == 4) end_rc = ESP_FAIL;
        if (mode == 5) boot_rc = ESP_FAIL;
        assert(ota_start() == ESP_OK);
        if (mode < 6) assert(ota_push(packet, 64));
        if (mode == 7) assert(!ota_push(nullptr, 1));
        if (mode == 8) assert(!ota_push(packet, 0));
        if (mode == 9) assert(!ota_push(packet, 65));
        assert(ota_finish(mode == 0 ? 63 : mode == 1 ? 0 : 64) != ESP_OK);
        assert(!ota_is_active());
        // start 等待错误中断的旧线程退出后，才能检查资源回收结果和开始下一轮。
        assert(ota_start() == ESP_OK);
        assert(boot_calls == (mode == 5 ? 1 : 0));
        assert(abort_calls == ((mode == 4 || mode == 5) ? 0 : 1));
        assert(ota_finish(0) == ESP_ERR_INVALID_SIZE);
    }
    reset();
    assert(ota_start() == ESP_OK);
    assert(ota_push(packet, 1));
    assert(ota_finish(1) == ESP_OK);
}
'''
relay = (source / "data_relay.cpp").read_text()
network_init = relay[relay.index('extern "C" bool data_relay_udp_init'):relay.index('extern "C" void data_relay_init')]
for thread in ("cdc_receive_thread", "cdc_send_thread"):
    assert f'{thread}.stop(true)' in network_init
    assert f'{thread}.start(' in network_init
    assert thread not in relay[relay.index('extern "C" void data_relay_init'):]
cdc_worker = relay[relay.index('static void cdc_receive_task'):relay.index('static void udp_receive_task')]
assert "ota_" not in cdc_worker
usb = (source / "receiver_usb.c").read_text()
usb_fragment = usb[usb.index('bool receiver_usb_ota_pack_status_report'):usb.index('static const char hello_logo')]
ota_defines = "\n".join(line for line in (source / "receiver_usb.h").read_text().splitlines()
                        if line.startswith("#define RECEIVER_HID_") and "OTA" in line)
usb_support = '''#include "ota.h"
#include <stddef.h>
typedef int cdcacm_event_t;
#define ESP_LOGW(...) ((void)0)
bool receiver_usb_send_hid(uint16_t, uint8_t, uint8_t *, uint8_t);
esp_err_t tinyusb_cdcacm_read(int, uint8_t *, size_t, size_t *);
bool data_relay_cdc_push(uint8_t *, size_t);
'''
with tempfile.TemporaryDirectory(prefix="ota-test-") as directory:
    temp = Path(directory)
    for name, content in headers.items():
        target = temp / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content)
    test_source = temp / "test.cpp"
    test_source.write_text(harness)
    callback_source = temp / "usb_callback.c"
    callback_source.write_text(usb_support + ota_defines + "\n" + usb_fragment +
                               "\nvoid run_cdc_rx(void) { cdc_rx(0, NULL); }\n")
    callback_object = temp / "usb_callback.o"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(temp),
                    "-I", str(source), "-c", str(callback_source), "-o", str(callback_object)], check=True)
    binary = temp / "ota_test"
    subprocess.run(["g++", "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror",
                    "-DLOG_LEVEL=0", "-I", str(temp), "-I", str(source),
                    str(test_source), str(source / "ota.cpp"), str(source / "safe_thread.cpp"),
                    str(callback_object), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=20)
print("OTA 双线程、1/30 队列、排空、非阻塞中断、句柄安全回收、重启等待及 CDC 分流测试通过")
