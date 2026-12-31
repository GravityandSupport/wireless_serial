#include "data_relay.h"

#include <vector>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <fcntl.h>
#include <unistd.h>

#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "ThreadSafeBoundedQueue.h"
#include "safe_thread.h"
#include "ota.h"

#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "receiver_def.h"
#include "receiver_scan.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "system_state.h"
#include "receiver_connect.h"
#include "nvs_config.h"
#include "receiver_send.h"
#include "wifi_ap.h"
#include "esp_wifi.h"

extern "C" {
#include "receiver_usb.h"
}

// 这个尽量大一点，因为cdc一次只有64个字节，大数据到来时队列上限低容易丢数据
constexpr size_t CDC_DATA_QUEUE_CAPACITY = 100; 
ThreadSafeBoundedQueue<std::vector<uint8_t>> cdc_data_queue(
    CDC_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// 队列保存 UDP 接收数据及本地待发给主机的数据；网络收包上限保持 1024 字节。
constexpr size_t UDP_DATA_QUEUE_CAPACITY = 15;
constexpr size_t UDP_DATA_MAX_SIZE = 1024;
ThreadSafeBoundedQueue<std::vector<uint8_t>> udp_data_queue(
    UDP_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// TCP 与 UDP 链路各自独立：CDC→TCP 与 TCP→CDC 均单独入队，避免两条链路互相抢占数据。
// 收包上限与 UDP 保持一致（1024 字节），队列满时丢新包。
constexpr size_t CDC_TCP_QUEUE_CAPACITY = CDC_DATA_QUEUE_CAPACITY;
constexpr size_t TCP_DATA_QUEUE_CAPACITY = UDP_DATA_QUEUE_CAPACITY;
constexpr size_t TCP_DATA_MAX_SIZE = UDP_DATA_MAX_SIZE;
ThreadSafeBoundedQueue<std::vector<uint8_t>> cdc_tcp_queue(
    CDC_TCP_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);
ThreadSafeBoundedQueue<std::vector<uint8_t>> tcp_data_queue(
    TCP_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// 中继 I/O 线程统一栈预算；直接传给各线程，不再修改调用任务的 pthread 配置。
constexpr size_t RELAY_IO_STACK_SIZE = 4096;

// HID 队列保留 10 条报告，每条最多 64 字节；队列满时丢弃新数据。
constexpr size_t HID_DATA_QUEUE_CAPACITY = 10;
ThreadSafeBoundedQueue<std::vector<uint8_t>> hid_data_queue(
    HID_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// BLE 队列按值保存完整 ATT 数据，不附加连接句柄，回调返回后不依赖协议栈的 mbuf。
constexpr size_t BLE_DATA_QUEUE_CAPACITY = 10;
ThreadSafeBoundedQueue<std::vector<uint8_t>> ble_data_queue(
    BLE_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// 事件按编号逐条保存；队列满时丢新事件，不覆盖尚未处理的事件。
constexpr size_t EVENT_QUEUE_CAPACITY = 10;
ThreadSafeBoundedQueue<uint8_t> event_queue(
    EVENT_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);

SafeThread cdc_receive_thread;
SafeThread udp_receive_thread;
SafeThread cdc_send_thread;
SafeThread tcp_receive_thread;    // TCP 监听与接收
SafeThread cdc_tcp_send_thread;   // CDC→TCP 发送
SafeThread tcp_cdc_send_thread;   // TCP→CDC 发送
SafeThread hid_receive_thread;
SafeThread ble_receive_thread;
SafeThread event_thread;

// TCP 服务端仅维护一个已连接客户端；新连入替换旧连接。
// 该句柄由 tcp_receive_task accept/关闭，发送线程持同一把锁读取并发送，
// 避免 socket 关闭后被复用导致向新连接误写旧数据。
static std::mutex tcp_client_mutex;
static int tcp_client_fd = -1;

// =====================================================================================

// BLE 端口数据固定为 4 字节大端；先提升为无符号 32 位再移位，避免符号扩展。
static uint32_t ble_config_read_u32(const uint8_t data[4])
{
    return (static_cast<uint32_t>(data[0]) << 24) |
           (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) | data[3];
}

extern "C" bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length)
{
    if (data == nullptr && length != 0) {
        return false;
    }
    // 长度字段只计数据；允许空数据，普通 ATT 写入的 MTU 限制由底层发送接口检查。
    uint8_t frame[BLE_CONFIG_FRAME_MAX];
    frame[0] = 'B';
    frame[1] = 'L';
    frame[2] = 'E';
    frame[3] = function;
    frame[4] = length;
    if (length != 0) {
        std::memcpy(frame + BLE_CONFIG_HEADER_SIZE, data, length);
    }
    const uint16_t frame_length = BLE_CONFIG_HEADER_SIZE + static_cast<uint16_t>(length);
    system_state_lock();
    const uint16_t handle = system_state_get()->ble_config_handle;
    system_state_unlock();
    // 等待 BLE 写入结果前释放状态锁，防止回调访问共享状态时相互等待。
    return receiver_ble_send_data(handle, frame, frame_length);
}

extern "C" bool receiver_send_uart_config(void)
{
    uint8_t payload[BLE_CONFIG_UART_DATA_SIZE];
    system_state_lock();
    const system_state_t *state = system_state_get();
    const uint32_t baud_rate = state->baud_rate;
    payload[4] = state->data_bits;
    payload[5] = state->stop_bits;
    payload[6] = state->parity;
    system_state_unlock();

    // 协议沿用 USB CDC 取值；只校验协议范围，不擅自限制发送端尚未定义的硬件支持组合。
    if (baud_rate == 0 || payload[4] < 5 || payload[4] > 8 ||
        payload[5] > BLE_CONFIG_STOP_BITS_2 || payload[6] > BLE_CONFIG_PARITY_SPACE) {
        return false;
    }
    // 显式组装二进制字段，不发送结构体内存，避免填充、主机字节序及并发更新导致混帧。
    payload[0] = static_cast<uint8_t>(baud_rate >> 24);
    payload[1] = static_cast<uint8_t>(baud_rate >> 16);
    payload[2] = static_cast<uint8_t>(baud_rate >> 8);
    payload[3] = static_cast<uint8_t>(baud_rate);
    // 复用现有事件线程保存 CDC 参数，USB 回调不写 Flash；失败仅记录错误，继续下发。
    ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(baud_rate, &baud_rate, sizeof(baud_rate)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(data_bits, &payload[4], sizeof(payload[4])));
    ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(stop_bits, &payload[5], sizeof(payload[5])));
    ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(parity, &payload[6], sizeof(payload[6])));
    // BLE 写入可能等待回调，必须在状态锁外复用通用配置发送接口。
    return receiver_config_write(BLE_CONFIG_FUNC_UART, payload, sizeof(payload));
}

extern "C" bool data_relay_ble_push(const struct os_mbuf *om)
{
    if (om == nullptr) {
        return false;
    }
    const uint16_t length = OS_MBUF_PKTLEN(om);
    if (length == 0 || length > BLE_CONFIG_FRAME_MAX) {
        return false;
    }

    // mbuf 可能由多段组成，必须完整复制后再入队，不能仅使用首段的数据指针。
    std::vector<uint8_t> received(length);
    if (ble_hs_mbuf_to_flat(om, received.data(), length, nullptr) != 0) {
        return false;
    }
    return ble_data_queue.push(std::move(received));
}

static void ble_receive_task(void)
{
    std::vector<uint8_t> received;
    while (ble_receive_thread.isRunning()) {
        // 有限等待使 stop(true) 能在空队列时及时等待线程退出，重启不关闭或清空队列。
        if (!ble_data_queue.timed_pop(received, 20)) {
            continue;
        }
        // 先确认完整帧头，再访问功能码和长度；一个 ATT 值必须恰好是一帧。
        if (received.size() < BLE_CONFIG_HEADER_SIZE || received.size() > BLE_CONFIG_FRAME_MAX ||
            received[0] != 'B' || received[1] != 'L' || received[2] != 'E' ||
            received.size() != BLE_CONFIG_HEADER_SIZE + static_cast<size_t>(received[4])) {
            continue;
        }
        const uint8_t function_code = received[3];
        const uint8_t data_length = received[4];
        const uint8_t *payload = received.data() + BLE_CONFIG_HEADER_SIZE;

        switch (function_code) {
        case BLE_CONFIG_FUNC_IPV4: { // 发送端→接收端：4 字节网络序 IPv4。
            if (data_length != 4) { break; }
            struct in_addr address = {};
            std::memcpy(&address.s_addr, payload, sizeof(address.s_addr));
            char ipv4[sizeof(((system_state_t *)0)->remote_ip)] = {};
            // 不接受未指定、广播和组播地址，转换成功后才更新共享端点。
            if (address.s_addr == htonl(INADDR_ANY) || address.s_addr == htonl(INADDR_BROADCAST) ||
                IN_MULTICAST(ntohl(address.s_addr)) || inet_ntop(AF_INET, &address, ipv4, sizeof(ipv4)) == nullptr) {
                break;
            }
            system_state_lock();
            system_state_t *state = system_state_get();
            std::memcpy(state->remote_ip, ipv4, sizeof(ipv4));
            // IP 标记新一轮端点快照，先清除旧端口，等待后续端口帧补齐。
            state->remote_port = 0;
            system_state_unlock();
            ESP_LOGI("data_relay", "Received remote IPv4=%s", ipv4);
            break;
        }
        case BLE_CONFIG_FUNC_UDP_PORT: { // 发送端→接收端：4 字节大端端口，1000..9999。
            if (data_length != 4) { break; }
            const uint32_t port = ble_config_read_u32(payload);
            if (port < 1000 || port > 9999) { break; }
            system_state_lock();
            system_state_t *state = system_state_get();
            state->remote_port = static_cast<uint16_t>(port);
            // 模式与端口同锁快照；解锁后只投递当前中继模式对应的启动事件。
            const uint8_t relay_mode = state->relay_mode;
            system_state_unlock();
            // 先发布端口再解锁投递；网络初始化由事件线程执行，不持状态锁等待。
            if (relay_mode == RELAY_MODE_UDP) {
                if (!data_relay_event_push(RECEIVER_EVENT_START_UDP)) {
                    ESP_LOGW("data_relay", "Failed to enqueue start UDP event");
                }
            } else { // 默认 RELAY_MODE_TCP；非法值已在开机加载时回落 TCP
                if (!data_relay_event_push(RECEIVER_EVENT_START_TCP)) {
                    ESP_LOGW("data_relay", "Failed to enqueue start TCP event");
                }
            }
            ESP_LOGI("data_relay", "Received remote UDP port=%lu relay_mode=%s",
                     (unsigned long)port, relay_mode == RELAY_MODE_UDP ? "UDP" : "TCP");
            break;
        }
        default:
            // 未定义或尚未实现的功能码不改变配置，也不触发业务事件。
            break;
        }
    }
}

static void handle_start_ble_receive(void)
{
    // 仅由事件线程串行重启，等待旧线程完全退出后才能替换回调并启动。
    ble_receive_thread.stop(true);
    ble_receive_thread.set_callback(ble_receive_task);
    ble_receive_thread.start("ble_receive");
}

// =====================================================================================

extern "C" bool data_relay_hid_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }

    return hid_data_queue.push(std::vector<uint8_t>(data, data + length));
}

static void hid_receive_task(void)
{
    std::vector<uint8_t> data;
    while (hid_receive_thread.isRunning()) {
        data.clear();
        // 有限等待，确保停止或暂停线程时能及时返回状态循环。
        if (!hid_data_queue.timed_pop(data, 20)) {
            continue;
        }

        // 先检查固定帧头再访问字段；报告尾部允许补零，长度只计算有效数据内容。
        if (data.size() < RECEIVER_HID_HEADER_SIZE || data[0] != 0xAA || data[1] != 0x55) {
            continue;
        }
        const uint16_t function_code = (static_cast<uint16_t>(data[2]) << 8) | data[3];
        const uint8_t sub_function_code = data[4];
        const uint8_t data_length = data[5];
        if (data_length > RECEIVER_HID_MAX_DATA_SIZE ||
            data_length > data.size() - RECEIVER_HID_HEADER_SIZE) {
            continue;
        }
        const uint8_t *payload = data.data() + RECEIVER_HID_HEADER_SIZE;

        switch (function_code) {
        case RECEIVER_HID_FUNC_BLE: //蓝牙事件
            switch (sub_function_code) { 
            case RECEIVER_HID_SUB_BLE_SCAN: { // 蓝牙扫描
                // 实际扫描及结果上报由现有事件处理函数执行，不在 HID 线程中等待。
                if (!data_relay_event_push(RECEIVER_EVENT_SCAN_BLE)) {
                    ESP_LOGW("data_relay", "Scan event enqueue failed");
                }
                break;
            }
            case RECEIVER_HID_SUB_BLE_CONNECT: { // 蓝牙连接
                // 沿用已有 7 字节编码：地址类型 + 原始 MAC，不反转字节或复制结构体填充。
                if (data_length != 7) {break;}
                system_state_lock();
                system_state_t *state = system_state_get();
                state->await_ble_mac.type = payload[0];
                std::memcpy(state->await_ble_mac.val, payload + 1, sizeof(state->await_ble_mac.val));
                system_state_unlock();

                // 先完整保存地址再解锁投递；处理时读取最新待连接地址。
                if (!data_relay_event_push(RECEIVER_EVENT_CONNECT_BLE)) {
                    ESP_LOGW("data_relay", "Connection event enqueue failed");
                }
                break;
            }
            default:
                break;
            }
            break;
        case RECEIVER_HID_FUNC_WIFI:
            switch (sub_function_code) {
            case RECEIVER_HID_SUB_WIFI_AP_DEFAULT: {
                if (data_length != 1 || (payload[0] != RECEIVER_HID_AP_AUTO_CREDENTIALS && payload[0] != RECEIVER_HID_AP_CUSTOM_CREDENTIALS)) {
                    ESP_LOGW("data_relay", "AP credential mode requires one byte: 00 or 01");
                    break;
                }
                system_state_lock();
                system_state_t *state = system_state_get();
                const bool use_custom_credentials = payload[0] == RECEIVER_HID_AP_CUSTOM_CREDENTIALS;
                const bool mode_changed = state->use_custom_wifi_credentials != use_custom_credentials;
                state->use_custom_wifi_credentials = use_custom_credentials;
                system_state_unlock();
                // 写 Flash 不持状态锁；重复设置仍可重试上次失败的持久化。
                ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(use_custom_wifi_credentials, &use_custom_credentials, sizeof(use_custom_credentials)));
                // 重复设置同一模式不重启；比较和更新在同一锁内完成，事件仍在解锁后投递。
                if (mode_changed && !data_relay_event_push(RECEIVER_EVENT_WIFI_AP)) {
                    ESP_LOGW("data_relay", "AP mode updated, but restart event queue full");
                }
                break;
            }
            case RECEIVER_HID_SUB_WIFI_SET_SSID: {
                if (data_length == 0 || data_length > WIFI_SSID_MAX || std::memchr(payload, '\0', data_length) != NULL) {
                    ESP_LOGW("data_relay", "Invalid AP SSID length or embedded NUL");
                    break;
                }
                // 完整数组补零，状态与 NVS 复用同一份快照，Flash 写入不持状态锁。
                char ssid[WIFI_SSID_MAX + 1] = {};
                std::memcpy(ssid, payload, data_length);
                system_state_lock();
                system_state_t *state = system_state_get();
                std::memcpy(state->ssid, ssid, sizeof(ssid));
                system_state_unlock();
                ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(ssid, ssid, sizeof(ssid)));
                if (!data_relay_event_push(RECEIVER_EVENT_WIFI_AP)) {
                    ESP_LOGW("data_relay", "SSID updated, but AP restart event queue full");
                }
                break;
            }
            case RECEIVER_HID_SUB_WIFI_SET_PASS: {
                if ((data_length != 0 && (data_length < 8 || data_length > RECEIVER_HID_MAX_DATA_SIZE)) || std::memchr(payload, '\0', data_length) != NULL) {
                    ESP_LOGW("data_relay", "Invalid AP password length or embedded NUL");
                    break;
                }
                /* 清除旧密码尾部；允许零长度配置，表示开放 AP。 */
                char pass[WIFI_PASSWORD_MAX + 1] = {};
                std::memcpy(pass, payload, data_length);
                system_state_lock();
                system_state_t *state = system_state_get();
                std::memcpy(state->pass, pass, sizeof(pass));
                // 自动模式也保存自定义密码，但仅自定义模式下需要立即应用；不能在解锁后读取 state。
                const bool restart_ap = state->use_custom_wifi_credentials;
                system_state_unlock();
                ESP_ERROR_CHECK_WITHOUT_ABORT(NVS_CONFIG_WRITE(pass, pass, sizeof(pass)));
                if (restart_ap && !data_relay_event_push(RECEIVER_EVENT_WIFI_AP)) {
                    ESP_LOGW("data_relay", "Password updated, but AP restart event queue full");
                }
                break;
            }
            default:
                ESP_LOGW("data_relay", "Unknown AP configuration sub-function: 0x%02X", (unsigned)sub_function_code);
                break;
            }
            break;
        case RECEIVER_HID_FUNC_OTA:
            switch (sub_function_code) {
            case RECEIVER_HID_SUB_OTA_START: {
                const esp_err_t result = data_length == 0 ? ota_start() : ESP_ERR_INVALID_ARG;
                if (result == ESP_OK) {
                    system_state_lock();
                    system_state_get()->ota_in_progress = true;
                    system_state_unlock();
                }
                receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA,
                    result == ESP_OK ? RECEIVER_HID_SUB_OTA_START : RECEIVER_HID_SUB_OTA_FAILED,
                    nullptr, 0);
                break;
            }
            case RECEIVER_HID_SUB_OTA_BLOCK_END: {
                if (data_length != 2 || !ota_is_active()) {
                    receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_FAILED, nullptr, 0);
                    break;
                }
                // 同一块的尾包也按实际长度封口；只有完整入写队列才回复 00，否则清空后重发整块。
                const uint16_t block_length = (static_cast<uint16_t>(payload[0]) << 8) | payload[1];
                receiver_usb_ota_pack_status_report(ota_commit_block(block_length) ? RECEIVER_HID_OTA_RECEIVED : RECEIVER_HID_OTA_RETRY);
                break;
            }
            case RECEIVER_HID_SUB_OTA_FINISH: {
                esp_err_t result = ESP_ERR_INVALID_ARG;
                if (data_length == 4) {
                    // 固件总长度为四字节大端，不依赖 CPU 字节序或数据对齐。
                    const uint32_t image_size = (static_cast<uint32_t>(payload[0]) << 24) |
                        (static_cast<uint32_t>(payload[1]) << 16) |
                        (static_cast<uint32_t>(payload[2]) << 8) | payload[3];
                    result = ota_finish(image_size);
                }
                receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA, result == ESP_OK ? RECEIVER_HID_SUB_OTA_COMPLETE : RECEIVER_HID_SUB_OTA_FAILED, nullptr, 0);
                SafeThread::sDelay(3);
                if (result == ESP_OK){
                    esp_restart(); // 重启设备
                }
                break;
            }
            default:
                break;
            }
            break;
        default:
            break;
        }
    }
}

// =====================================================================================

extern "C" bool data_relay_cdc_push(uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }

    // 按当前中继模式只投递对应链路的发送队列；未启动链路的队列不再积压。
    // 系统状态锁只保护模式快照，短暂持锁不影响 USB 回调时序。
    system_state_lock();
    const uint8_t relay_mode = system_state_get()->relay_mode;
    system_state_unlock();
    const std::vector<uint8_t> packet(data, data + length);
    if (relay_mode == RELAY_MODE_UDP) {
        return cdc_data_queue.push(packet);
    }
    // 默认 RELAY_MODE_TCP；非法值已在开机加载时回落 TCP。
    return cdc_tcp_queue.push(packet);
}

static void cdc_receive_task(int sockfd, struct in_addr udp_ip, uint16_t udp_port)
{
    struct sockaddr_in destination = {};
    destination.sin_family = AF_INET;
    destination.sin_addr = udp_ip;
    destination.sin_port = htons(udp_port);
    std::vector<uint8_t> data;
    // 在线程函数内部持续取队列并发送，停止或暂停后返回 SafeThread 的状态循环。
    while (cdc_receive_thread.isRunning()) {
        data.clear();
        if (cdc_data_queue.timed_pop(data, 20)) {
            // udp_data_queue.push(data);
            const ssize_t sent = sendto(sockfd, data.data(), data.size(),
                                        MSG_DONTWAIT,
                                        reinterpret_cast<const struct sockaddr *>(&destination),
                                        sizeof(destination));
            if (sent == static_cast<ssize_t>(data.size())) {
                
            } else {
                // 保持当前逻辑：失败延时后取下一条，不额外加入当前数据重试流程。
                SafeThread::msDelay(20);
            }
        }
    }
}

// CDC→TCP 发送线程：非阻塞发送，短写时只续传后缀，有限次重试后仍发不完则丢弃剩余。
// 无客户端连入时直接丢弃当前数据，避免旧 CDC 数据在下次连接建立后突发。
static void cdc_tcp_send_task(void)
{
    std::vector<uint8_t> data;
    constexpr uint32_t MAX_SEND_ATTEMPTS = 3;
    while (cdc_tcp_send_thread.isRunning()) {
        data.clear();
        if (!cdc_tcp_queue.timed_pop(data, 20)) {
            continue;
        }

        size_t sent_total = 0;
        for (uint32_t attempt = 0; attempt < MAX_SEND_ATTEMPTS && sent_total < data.size(); ++attempt) {
            bool retryable = false;
            {
                std::lock_guard<std::mutex> lk(tcp_client_mutex);
                if (tcp_client_fd < 0) {
                    break;
                }
                const ssize_t sent = send(tcp_client_fd, data.data() + sent_total,
                                          data.size() - sent_total, MSG_DONTWAIT);
                if (sent > 0) {
                    sent_total += static_cast<size_t>(sent);
                    retryable = sent_total < data.size();
                } else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                    retryable = true;
                }
            }
            if (retryable && attempt + 1 < MAX_SEND_ATTEMPTS) {
                SafeThread::msDelay(10);
            }
        }
    }
}

// =====================================================================================

static uint8_t udp_receive_buffer[UDP_DATA_MAX_SIZE];
static void udp_receive_task(int sockfd)
{
    while (udp_receive_thread.isRunning()) {
        // select 会修改集合和超时值，每次等待前必须重新设置。
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sockfd, &read_fds);
        struct timeval timeout = {};
        timeout.tv_sec = 1;
        const int ready = select(sockfd + 1, &read_fds, nullptr, nullptr, &timeout);

        if (ready < 0) {
            SafeThread::msDelay(20);
            continue;
        }
        if (ready == 0 || !FD_ISSET(sockfd, &read_fds)) {
            continue;
        }

        const ssize_t received = recvfrom(sockfd, udp_receive_buffer, UDP_DATA_MAX_SIZE, 0, nullptr, nullptr);
        if (received < 0) {
            // 非阻塞 socket 在就绪状态变化时可能返回 EAGAIN，不作为有效数据入队。
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                SafeThread::msDelay(20);
            }
            continue;
        }
        if (received == 0) {
            continue;
        }

        // 队列复制整包数据；满时丢新包，不覆盖旧数据，也不等待消费者腾出空间。
        data_relay_udp_push(udp_receive_buffer, static_cast<size_t>(received));
    }
}

// =====================================================================================

static uint8_t tcp_receive_buffer[TCP_DATA_MAX_SIZE];

// TCP 服务端接收线程：参考 udp_receive_task 的 select + 整包入队逻辑，
// 额外负责 accept 与连接断开回收。只保留一个已连接客户端，新连入替换旧连接。
static void tcp_receive_task(int listen_fd)
{
    while (tcp_receive_thread.isRunning()) {
        // select 会修改集合和超时值，每次等待前必须重新设置。
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_fd, &read_fds);
        int max_fd = listen_fd;
        int client_fd = -1;
        {
            std::lock_guard<std::mutex> lk(tcp_client_mutex);
            client_fd = tcp_client_fd;
            if (client_fd >= 0) {
                FD_SET(client_fd, &read_fds);
                if (client_fd > max_fd) {
                    max_fd = client_fd;
                }
            }
        }

        // 200 ms 超时兼顾新连接、断开回收和 stop(true) 时及时退出。
        struct timeval timeout = {};
        timeout.tv_usec = 200000;
        const int ready = select(max_fd + 1, &read_fds, nullptr, nullptr, &timeout);
        if (ready < 0) {
            SafeThread::msDelay(20);
            continue;
        }
        if (ready == 0) {
            continue;
        }

        // 先处理旧客户端数据，再处理新连入，避免同一轮 accept 替换连接后误用已关闭的旧 fd。
        if (client_fd >= 0 && FD_ISSET(client_fd, &read_fds)) {
            const ssize_t received = recv(client_fd, tcp_receive_buffer, sizeof(tcp_receive_buffer), 0);
            if (received > 0) {
                // 与 UDP 一致：整包复制入队，满时丢新包，不覆盖旧数据。
                data_relay_tcp_push(tcp_receive_buffer, static_cast<size_t>(received));
            } else if (received == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                // 对端关闭或连接出错：回收客户端句柄，回到等待连入状态。
                std::lock_guard<std::mutex> lk(tcp_client_mutex);
                if (tcp_client_fd == client_fd) {
                    close(tcp_client_fd);
                    tcp_client_fd = -1;
                    ESP_LOGI("data_relay", "TCP client disconnected");
                }
            }
        }

        if (FD_ISSET(listen_fd, &read_fds)) {
            struct sockaddr_in client_addr = {};
            socklen_t addr_len = sizeof(client_addr);
            const int accepted = accept(listen_fd,
                                        reinterpret_cast<struct sockaddr *>(&client_addr),
                                        &addr_len);
            if (accepted >= 0) {
                const int flags = fcntl(accepted, F_GETFL, 0);
                if (flags < 0 || fcntl(accepted, F_SETFL, flags | O_NONBLOCK) < 0) {
                    close(accepted);
                } else {
                    std::lock_guard<std::mutex> lk(tcp_client_mutex);
                    if (tcp_client_fd >= 0) {
                        close(tcp_client_fd);
                    }
                    tcp_client_fd = accepted;
                    ESP_LOGI("data_relay", "TCP client connected");
                }
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                SafeThread::msDelay(20);
            }
        }
    }
}

// =====================================================================================

// 普通任务调用，由调用方串行发送；attempt_count 为本次最多尝试次数，0 表示不尝试。
// queued 必须有效，返回本次实际入队字节数；false 也可能已经部分入队，不可重发这部分。
extern "C" bool data_relay_usb_cdc_send(const uint8_t *data, size_t length,
                                        uint32_t attempt_count, size_t *queued)
{
    if (queued == nullptr) {
        return false;
    }
    *queued = 0;
    if ((data == nullptr && length != 0) ||
        !tusb_cdc_acm_initialized(TINYUSB_CDC_ACM_0) ||
        !tud_cdc_n_connected(TINYUSB_CDC_ACM_0)) {
        return false;
    }

    for (uint32_t attempt = 0; attempt < attempt_count; ++attempt) {
        if (*queued < length) {
            *queued += tinyusb_cdcacm_write_queue(
                TINYUSB_CDC_ACM_0, data + *queued, length - *queued);
        }

        // 非阻塞 flush；全部入队后仍需继续 flush，不能将入队完成视为发送完成。
        const esp_err_t rc = tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
        if (*queued == length && rc == ESP_OK) {
            return true;
        }
        if (rc != ESP_OK && rc != ESP_ERR_NOT_FINISHED) {
            return false;
        }
        if (attempt + 1 < attempt_count) {
            SafeThread::msDelay(10);
        }
    }
    return false;
}

extern "C" bool data_relay_udp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }

    return udp_data_queue.push(std::vector<uint8_t>(data, data + length));
}

extern "C" bool data_relay_tcp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }

    return tcp_data_queue.push(std::vector<uint8_t>(data, data + length));
}

// UDP/TCP→CDC 共用同一发送流程：取队列、最多 3 次尝试、只续传尚未入队的后缀。
static void network_to_cdc_loop(ThreadSafeBoundedQueue<std::vector<uint8_t>> &queue, SafeThread &thread)
{
    std::vector<uint8_t> data;
    while (thread.isRunning()) {
        data.clear();
        if (!queue.timed_pop(data, 20)) {
            continue;
        }

        size_t queued = 0;
        // 每次只发送尚未入队的后缀；全部入队后以零长度继续 flush。
        const bool sent = data_relay_usb_cdc_send(data.data(), data.size(), 3, &queued);
        if (sent && queued == data.size()) {
            
        }else{ // 发送失败
            
        }
    }
}

static void cdc_send_task(void)
{
    network_to_cdc_loop(udp_data_queue, cdc_send_thread);
}

static void tcp_cdc_send_task(void)
{
    network_to_cdc_loop(tcp_data_queue, tcp_cdc_send_thread);
}

// =====================================================================================

/* 首次使用时生成四位端口，后续复用；不因重复下发更换已由 UDP 监听的端口。 */
static uint16_t ensure_local_port(void)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (state->local_port == 0) {
        state->local_port = (uint16_t)(1000 + esp_random() % 9000);
    }
    uint16_t port = state->local_port;
    system_state_unlock();
    return port;
}

static void handle_send_local_endpoint(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    uint16_t ipv4_handle = state->ble_ipv4_handle;
    uint16_t port_handle = state->ble_port_handle;
    system_state_unlock();
    if (ipv4_handle == 0 || port_handle == 0) {
        ESP_LOGW("data_relay", "Local endpoint write skipped; BLE is not ready");
        return;
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif == NULL || !esp_netif_is_netif_up(netif)) {
        ESP_LOGW("data_relay", "Local endpoint write skipped; AP interface is not up");
        return;
    }
    esp_err_t err = esp_netif_get_ip_info(netif, &ip_info);
    if (err != ESP_OK || ip_info.ip.addr == 0) {
        ESP_LOGW("data_relay", "Local endpoint write skipped; AP IPv4 unavailable; rc=%d", err);
        return;
    }
    char ipv4[16];
    char port[6];
    /* 首次端点下发可能早于 UDP 初始化，先生成端口，避免发送 0 被对端拒绝。 */
    uint16_t local_port = ensure_local_port();
    snprintf(ipv4, sizeof(ipv4), IPSTR, IP2STR(&ip_info.ip));
    snprintf(port, sizeof(port), "%u", (unsigned)local_port);
    if (!receiver_ble_send_data(ipv4_handle, ipv4, (uint16_t)strlen(ipv4))) {
        ESP_LOGW("data_relay", "IPv4 write failed");
        return;
    }
    ESP_LOGI("data_relay", "IPv4 write succeeded");

    if (!receiver_ble_send_data(port_handle, port, (uint16_t)strlen(port))) {
        ESP_LOGW("data_relay", "Port write failed");
        return;
    }
    ESP_LOGI("data_relay", "Port write succeeded");
}

// ======================================================================

static void handle_start_udp(void)
{
    ensure_local_port();
    char remote_ip[sizeof(((system_state_t *)0)->remote_ip)];
    system_state_lock();
    const system_state_t *state = system_state_get();
    uint16_t local_port = state->local_port;
    uint16_t remote_port = state->remote_port;
    memcpy(remote_ip, state->remote_ip, sizeof(remote_ip));
    system_state_unlock();
    remote_ip[sizeof(remote_ip) - 1] = '\0';

    ESP_LOGI("data_relay", "Start UDP; local_port=%u remote=%s:%u",
             (unsigned)local_port, remote_ip, (unsigned)remote_port);
    /* 状态中没有本地 IP，监听所有网卡；初始化会等待旧线程退出，不能持有状态锁调用。 */
    if (!data_relay_udp_init("0.0.0.0", local_port, remote_ip, remote_port)) {
        ESP_LOGE("data_relay", "Failed to initialize data relay; local_port=%u remote=%s:%u", (unsigned)local_port, remote_ip, (unsigned)remote_port);
    }
}

static void handle_start_tcp(void)
{
    const uint16_t local_port = ensure_local_port();
    ESP_LOGI("data_relay", "Start TCP server; local_port=%u", (unsigned)local_port);
    /* 与 UDP 复用已上报的本地端口（TCP/UDP 端口空间独立），监听所有网卡；
     * 初始化会等待旧线程退出，不能持有状态锁调用。 */
    if (!data_relay_tcp_init("0.0.0.0", local_port)) {
        ESP_LOGE("data_relay", "Failed to initialize TCP relay; local_port=%u", (unsigned)local_port);
    }
}

static void handle_connect_ble(void)
{
    system_state_lock();
    ble_addr_t address = system_state_get()->await_ble_mac;
    system_state_unlock();

    int rc = receiver_connect_device(&address);
    /* 根据 rc 上报请求失败；实际连接结果仍由连接回调异步上报。 */
    if (rc != 0) {
        ESP_LOGW("data_relay", "BLE connection request failed; rc=%d", rc);
        uint8_t status = RECEIVER_HID_CONNECT_FAILED; /* 连接请求失败，使用连接状态宏。 */
        receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_CONNECT_RESULT, &status, 1);
    }
}

static void handle_scan_ble(void)
{
    receiver_scan_request();
}

static void handle_write_cccd(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    const uint16_t connection = state->ble_conn_handle;
    const uint16_t cccd = state->ble_config_cccd_handle;
    // 等待订阅确认前复制地址，避免后续 HID 请求修改待连接地址。
    const ble_addr_t address = state->await_ble_mac;
    system_state_unlock();
    if (connection == BLE_HS_CONN_HANDLE_NONE || cccd == 0) {
        return;
    }

    // CCCD 使用 ATT 小端 0x0002；只在事件线程中等待确认，不持有系统状态锁。
    const uint8_t enable[] = {2, 0};
    const bool sent = receiver_ble_send_data(cccd, enable, sizeof(enable));

    if (sent) {
        // 订阅写入确认成功后，再由事件线程启动 BLE 接收处理。
        if (!data_relay_event_push(RECEIVER_EVENT_START_BLE_RECEIVE)) {
            ESP_LOGW("data_relay", "Failed to enqueue BLE receive start event");
        }
        // USB 参数可能早于 BLE 连接到达；每次订阅就绪后重发最新快照，断连不清除串口参数。
        if (!data_relay_event_push(RECEIVER_EVENT_SEND_UART_CONFIG)) {
            ESP_LOGW("data_relay", "Failed to enqueue UART configuration event");
        }
        if (!data_relay_event_push(RECEIVER_EVENT_WIFI_AP)) {
            ESP_LOGW("data_relay", "Failed to enqueue AP start event");
        }
        send_connection_status(RECEIVER_HID_CONNECT_SUCCESS);
        // 仅订阅成功后记住设备；Flash 写入在状态锁外，失败不撤销连接。
        const esp_err_t rc = NVS_CONFIG_WRITE(ble_mac, &address, sizeof(address));
        if (rc != ESP_OK) {
            ESP_LOGW("data_relay", "Failed to save last BLE address; rc=%d", rc);
        }
    } else {
        send_connection_status(RECEIVER_HID_CONNECT_FAILED);
        const int rc = ble_gap_terminate(connection, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) {
            ESP_LOGW("data_relay", "CCCD write failed; terminate failed; handle=%u rc=%d", (unsigned)connection, rc);
        }
    }
}

static void handle_start_ap(void)
{
    char ssid[WIFI_SSID_MAX + 1];
    char pass[WIFI_PASSWORD_MAX + 1];
    system_state_lock();
    const system_state_t *state = system_state_get();
    const bool use_custom_credentials = state->use_custom_wifi_credentials;
    if (use_custom_credentials) {
        std::memcpy(ssid, state->ssid, sizeof(ssid));
        std::memcpy(pass, state->pass, sizeof(pass));
    }
    system_state_unlock();
    // 自动模式在每次 AP 事件中生成局部凭据，不占用系统状态，也不持锁生成。
    if (!use_custom_credentials) {
        receiver_wifi_ap_generate_credentials(ssid, pass);
    }
    esp_err_t rc = receiver_wifi_ap_stop();
    if (rc == ESP_OK) {
        rc = receiver_wifi_ap_start(ssid, pass);
    }
    if (rc == ESP_OK) {
        // 通过中继队列读取并下发驱动实际配置，不再使用原事件组的凭据事件位。
        if (!data_relay_event_push(RECEIVER_EVENT_SEND_WIFI_CREDENTIALS)) {
            ESP_LOGW("data_relay", "Failed to enqueue Wi-Fi credentials event");
        }
    } else {
        ESP_LOGW("data_relay", "AP restart failed; rc=%s", esp_err_to_name(rc));
    }
}

static void handle_send_wifi_credentials(void)
{
    wifi_config_t config = {};
    const esp_err_t rc = esp_wifi_get_config(WIFI_IF_AP, &config);
    if (rc != ESP_OK) {
        ESP_LOGW("data_relay", "Failed to read current AP configuration; rc=%s", esp_err_to_name(rc));
        return;
    }
    // 驱动 SSID 满 32 字节时可能没有 NUL，本地缓冲多留一个字节，沿用原有拷贝边界。
    size_t ssid_length = config.ap.ssid_len;
    if (ssid_length == 0) {
        ssid_length = strnlen(reinterpret_cast<const char *>(config.ap.ssid), sizeof(config.ap.ssid));
    }
    if (ssid_length > WIFI_SSID_MAX) {
        ESP_LOGW("data_relay", "Invalid current AP SSID length: %u", (unsigned)ssid_length);
        return;
    }
    char ssid[WIFI_SSID_MAX + 1] = {};
    char pass[WIFI_PASSWORD_MAX + 1] = {};
    std::memcpy(ssid, config.ap.ssid, ssid_length);
    std::memcpy(pass, config.ap.password, sizeof(config.ap.password));
    if (wifi_credentials_valid(ssid, pass)) {
        system_state_lock();
        const system_state_t *state = system_state_get();
        const uint16_t ssid_handle = state->ble_wifi_ssid_handle;
        const uint16_t pass_handle = state->ble_wifi_password_handle;
        system_state_unlock();
        // 保持原有顺序：SSID 确认成功后才发送密码，等待期间不持状态锁。
        if (receiver_ble_send_data(ssid_handle, ssid, static_cast<uint16_t>(std::strlen(ssid)))) {
            ESP_LOGI("data_relay", "SSID write succeeded");
            if (receiver_ble_send_data(pass_handle, pass, static_cast<uint16_t>(std::strlen(pass)))) {
                ESP_LOGI("data_relay", "Password write succeeded");
            } else {
                ESP_LOGW("data_relay", "Password write failed");
            }
        } else {
            ESP_LOGW("data_relay", "SSID write failed");
        }
    } else {
        ESP_LOGW("data_relay", "Current AP credentials are invalid; skipping BLE write");
    }
}

extern "C" bool data_relay_event_push(uint8_t event)
{
    return event_queue.push(event);
}

static void event_task(void)
{
    uint8_t event = 0;
    while (event_thread.isRunning()) {
        if (!event_queue.timed_pop(event, 20)) {
            continue;
        }

        // 固定事件直接分发到本文件处理函数，不再维护动态注册表。
        switch (event) {
        case RECEIVER_EVENT_SEND_UART_CONFIG:
            if (!receiver_send_uart_config()) {
                ESP_LOGW("data_relay", "UART configuration BLE write failed");
            }
            break;
        case RECEIVER_EVENT_START_BLE_RECEIVE:
            handle_start_ble_receive();
            break;
        case RECEIVER_EVENT_SCAN_BLE:
            handle_scan_ble();
            break;
        case RECEIVER_EVENT_CONNECT_BLE:
            handle_connect_ble();
            break;
        case RECEIVER_EVENT_START_UDP:
            handle_start_udp();
            break;
        case RECEIVER_EVENT_START_TCP:
            handle_start_tcp();
            break;
        case RECEIVER_EVENT_SEND_LOCAL_ENDPOINT:
            handle_send_local_endpoint();
            break;
        case RECEIVER_EVENT_WRITE_CCCD:
            handle_write_cccd();
            break;
        case RECEIVER_EVENT_WIFI_AP:
            handle_start_ap();
            break;
        case RECEIVER_EVENT_SEND_WIFI_CREDENTIALS:
            handle_send_wifi_credentials();
            break;
        default:
            break;
        }
    }
}

// =====================================================================================


static int udp_init(struct in_addr receive_ip, uint16_t receive_port)
{
    // 收发共用此 socket，初始化时完成绑定，成功后才允许启动收发线程。
    const int sockfd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sockfd < 0) {
        ESP_LOGE("data_relay", "创建 UDP socket 失败");
        return -1;
    }

    // 保留已有标志，仅增加非阻塞模式；配置失败时回收本次创建的句柄。
    const int flags = fcntl(sockfd, F_GETFL, 0);
    if (flags < 0 || fcntl(sockfd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE("data_relay", "设置 UDP 非阻塞模式失败");
        close(sockfd);
        return -1;
    }

    struct sockaddr_in local_address = {};
    local_address.sin_family = AF_INET;
    local_address.sin_addr = receive_ip;
    local_address.sin_port = htons(receive_port);
    if (bind(sockfd, reinterpret_cast<const struct sockaddr *>(&local_address),
             sizeof(local_address)) < 0) {
        // 绑定失败时不发布不可用的句柄，允许下一次初始化重新创建。
        ESP_LOGE("data_relay", "绑定 UDP 接收地址失败");
        close(sockfd);
        return -1;
    }

    return sockfd;
}

static int tcp_init(struct in_addr listen_ip, uint16_t listen_port)
{
    const int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_fd < 0) {
        ESP_LOGE("data_relay", "创建 TCP socket 失败");
        return -1;
    }

    // 允许重启后立即重绑同一端口；失败仅记录，不放弃监听。
    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    // 保留已有标志，仅增加非阻塞模式；配置失败时回收本次创建的句柄。
    const int flags = fcntl(listen_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE("data_relay", "设置 TCP 非阻塞模式失败");
        close(listen_fd);
        return -1;
    }

    struct sockaddr_in local_address = {};
    local_address.sin_family = AF_INET;
    local_address.sin_addr = listen_ip;
    local_address.sin_port = htons(listen_port);
    if (bind(listen_fd, reinterpret_cast<const struct sockaddr *>(&local_address),
             sizeof(local_address)) < 0) {
        ESP_LOGE("data_relay", "绑定 TCP 监听地址失败");
        close(listen_fd);
        return -1;
    }
    // 单客户端模型，backlog 为 1；监听失败不发布不可用句柄，允许下一次初始化重试。
    if (listen(listen_fd, 1) < 0) {
        ESP_LOGE("data_relay", "TCP 监听失败");
        close(listen_fd);
        return -1;
    }

    return listen_fd;
}

extern "C" bool data_relay_tcp_init(const char *listen_ip, uint16_t listen_port)
{
    static int listen_fd = -1;

    struct in_addr local_ip = {};
    if (listen_ip == nullptr || listen_port == 0 ||
        inet_pton(AF_INET, listen_ip, &local_ip) != 1) {
        return false;
    }

    // 先停三条线程再关闭 socket，避免 recv/send/select 访问已关闭或已复用的句柄。
    tcp_receive_thread.stop(true);
    cdc_tcp_send_thread.stop(true);
    tcp_cdc_send_thread.stop(true);

    {
        std::lock_guard<std::mutex> lk(tcp_client_mutex);
        if (tcp_client_fd >= 0) {
            close(tcp_client_fd);
            tcp_client_fd = -1;
        }
    }
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
    listen_fd = tcp_init(local_ip, listen_port);
    if (listen_fd < 0) {
        return false;
    }

    cdc_tcp_queue.open();
    tcp_data_queue.open();

    tcp_receive_thread.set_callback(tcp_receive_task, listen_fd);
    cdc_tcp_send_thread.set_callback(cdc_tcp_send_task);
    tcp_cdc_send_thread.set_callback(tcp_cdc_send_task);

    tcp_receive_thread.start("tcp_receive", true, RELAY_IO_STACK_SIZE);
    cdc_tcp_send_thread.start("cdc_tcp_send", true, RELAY_IO_STACK_SIZE);
    tcp_cdc_send_thread.start("tcp_cdc_send", true, RELAY_IO_STACK_SIZE);

    ESP_LOGI("data_relay", "TCP relay initialized; listen=%s:%u io_stack=%u",
             listen_ip, (unsigned)listen_port, (unsigned)RELAY_IO_STACK_SIZE);
    return true;
}

extern "C" bool data_relay_udp_init(const char *receive_ip, uint16_t receive_port,
                                    const char *send_ip, uint16_t send_port)
{
    static int sockfd = -1;

    struct in_addr destination_ip = {};
    struct in_addr local_ip = {};
    if (receive_ip == nullptr || send_ip == nullptr || receive_port == 0 || send_port == 0 ||
        inet_pton(AF_INET, receive_ip, &local_ip) != 1 ||
        inet_pton(AF_INET, send_ip, &destination_ip) != 1) {
        return false;
    }

    cdc_receive_thread.stop(true);
    udp_receive_thread.stop(true);
    cdc_send_thread.stop(true);

    // 0 也是合法句柄，只有 -1 表示尚未创建或上次初始化失败。
    if (sockfd >= 0) {
        close(sockfd);
        sockfd = -1;
    }
    sockfd = udp_init(local_ip, receive_port);
    if (sockfd < 0) {
        return false;
    }

    // 回调参数按值保存，调用返回后不依赖传入 IP 字符串的生命周期。
    cdc_receive_thread.set_callback(cdc_receive_task, sockfd, destination_ip, send_port);
    udp_receive_thread.set_callback(udp_receive_task, sockfd);
    cdc_send_thread.set_callback(cdc_send_task);
    
    // 栈大小直接传给各线程，不再修改调用任务的 pthread 配置。
    udp_receive_thread.start("udp_receive", true, RELAY_IO_STACK_SIZE);
    cdc_receive_thread.start("cdc_receive", true, RELAY_IO_STACK_SIZE);
    cdc_send_thread.start("cdc_send", true, RELAY_IO_STACK_SIZE);

    ESP_LOGI("data_relay", "Data relay initialized; local=%s:%u remote=%s:%u io_stack=%u",
             receive_ip, (unsigned)receive_port, send_ip, (unsigned)send_port, (unsigned)RELAY_IO_STACK_SIZE);

    return true;
}

extern "C" void data_relay_init(void)
{
    // 先等待旧线程退出，再替换回调并启动；保留已有队列内容。
    hid_receive_thread.stop(true);
    event_thread.stop(true);

    hid_receive_thread.set_callback(hid_receive_task);
    event_thread.set_callback(event_task);

    hid_receive_thread.start("hid_receive");

    // 事件线程需要执行 Wi-Fi 初始化，默认 3072 字节栈不足；仅为该线程扩大栈。
    event_thread.start("receiver_event", true, 8192);
}
