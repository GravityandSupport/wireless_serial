"""编译真实 OTA 写入线程和 USB 回调，验证 2048 字节封口、尾包、重发和队列背压，不替代硬件测试。"""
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
static esp_err_t start_session() {
    const auto result = ota_start();
    if (result == ESP_OK) {
        // 与 HID START 分支一致，准备成功后再发布系统 OTA 状态。
        std::lock_guard<std::mutex> lock(state_mutex);
        system_state.ota_in_progress = true;
    }
    return result;
}
static void feed(const std::vector<uint8_t> &block) {
    for (size_t n = 0; n < block.size(); n += 64)
        assert(ota_push(block.data() + n, std::min<size_t>(64, block.size() - n)));
}
static bool seal(uint32_t length) {
    bool ok = ota_commit_block(length);
    receiver_usb_ota_pack_status_report(ok ? 0 : 1);
    return ok;
}
int main() {
    std::vector<uint8_t> block(2048);
    for (size_t i = 0; i < block.size(); ++i) block[i] = i;
    assert(!ota_push(block.data(), 1));
    assert(ota_finish(1) == ESP_ERR_INVALID_STATE);
    no_partition = true;assert(start_session() == ESP_ERR_NOT_FOUND);reset();
    begin_rc = ESP_FAIL;assert(start_session() == ESP_FAIL);assert(abort_calls == 0);reset();
    assert(start_session() == ESP_OK && state_is_ota());
    assert(ota_start() == ESP_ERR_INVALID_STATE);
    // CDC 每次仍读 64 字节，但整个块收到后也不能提前回复，必须等待 HID 封口。
    for (size_t i = 0; i < block.size(); i += 64)
        usb_input.emplace_back(block.begin() + i, block.begin() + i + 64);
    run_cdc_rx();assert(replies.empty() && relayed.empty());
    assert(seal(2048));expect_reply(0);
    const std::vector<uint8_t> tail{1, 2, 0, 4, 5, 6, 255};
    feed(tail);assert(seal(tail.size()));expect_reply(1);
    assert(ota_finish(block.size() + tail.size()) == ESP_OK);
    auto expected = block;expected.insert(expected.end(), tail.begin(), tail.end());
    assert(flash == expected && boot_calls == 1 && end_calls == 1);
    assert(write_id != std::this_thread::get_id());
    usb_input.push_back({4, 5, 6});run_cdc_rx();
    assert(relayed == (std::vector<std::vector<uint8_t>>{{4, 5, 6}}));
    // 短块、声明过小、超额块都丢弃整块；重传成功不能留下旧前缀或重复写入。
    reset();assert(start_session() == ESP_OK);
    feed(tail);assert(!seal(2048));expect_reply(0, 1);
    feed(block);assert(!seal(2047));expect_reply(1, 1);
    feed(block);assert(ota_push(tail.data(), 1));assert(!seal(2048));expect_reply(2, 1);
    assert(!ota_commit_block(0));assert(!ota_commit_block(2049));
    assert(!ota_push(nullptr, 1));assert(!ota_push(block.data(), 0));
    feed(block);assert(seal(2048));expect_reply(3);
    assert(ota_finish(2048) == ESP_OK && flash == block);
    // HID 封口先到时释放接收锁等待尾部 CDC 回调，不能让 USB 追加线程死锁。
    reset();assert(start_session() == ESP_OK);
    auto marker = std::async(std::launch::async, [] { return ota_commit_block(2048); });
    std::this_thread::sleep_for(5ms);feed(block);
    assert(marker.wait_for(2s) == std::future_status::ready && marker.get());
    assert(ota_finish(2048) == ESP_OK && flash == block);
    // Flash 阻塞时写队列满必须立即拒收当前整块，释放空间后重传，不得提前确认或阻塞 USB。
    reset();partition.size = 200000;block_write = true;assert(start_session() == ESP_OK);
    feed(block);assert(ota_commit_block(2048));
    {std::unique_lock<std::mutex> lock(gate);assert(changed.wait_for(lock, 2s, [] { return entered; }));}
    unsigned queued = 0;
    for (; queued < 100; ++queued) {feed(block);if (!ota_commit_block(2048)) break;}
    assert(queued == 50);
    {std::lock_guard<std::mutex> lock(gate);block_write = false;}changed.notify_all();
    for (unsigned i = 0; i < 1000; ++i) {
        {std::lock_guard<std::mutex> lock(gate);if (flash.size() == (queued + 1) * 2048) break;}
        std::this_thread::sleep_for(1ms);
    }
    feed(block);assert(ota_commit_block(2048));
    assert(ota_finish((queued + 2) * 2048) == ESP_OK);
    assert(flash.size() == (queued + 2) * 2048);
    // 中断不能提前释放仍在使用的句柄；新会话等待旧写入退出后再开始。
    reset();block_write = true;assert(start_session() == ESP_OK);feed(block);assert(ota_commit_block(2048));
    {std::unique_lock<std::mutex> lock(gate);assert(changed.wait_for(lock, 2s, [] { return entered; }));}
    auto aborter = std::async(std::launch::async, [] { ota_abort(); });
    assert(aborter.wait_for(100ms) == std::future_status::ready);aborter.get();
    assert(!state_is_ota() && abort_calls == 0);
    auto restart = std::async(std::launch::async, [] { return start_session(); });
    assert(restart.wait_for(20ms) == std::future_status::timeout);
    {std::lock_guard<std::mutex> lock(gate);block_write = false;}changed.notify_all();
    assert(restart.wait_for(2s) == std::future_status::ready && restart.get() == ESP_OK);
    assert(abort_calls == 1);assert(ota_finish(0) == ESP_ERR_INVALID_SIZE);
    // 总长错误、未封口尾包、Flash/镜像/分区切换失败均不得报告成功。
    for (unsigned mode = 0; mode < 6; ++mode) {
        reset();if (mode == 2) write_rc = ESP_FAIL;
        if (mode == 3) end_rc = ESP_FAIL;
        if (mode == 4) boot_rc = ESP_FAIL;
        assert(start_session() == ESP_OK);feed(tail);
        if (mode != 1) assert(ota_commit_block(tail.size()));
        const auto result = ota_finish(mode == 0 ? tail.size() - 1 : tail.size());
        assert((result == ESP_OK) == (mode == 5));
        assert(!ota_is_active() && !state_is_ota());
    }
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
print("OTA 2048 字节块、尾包封口、重发、满队列、排空、非阻塞中断及 CDC 分流测试通过")
