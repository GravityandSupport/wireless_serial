#include "data_relay.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "esp_log.h"
#include "esp_random.h"
#include "transmit_uart.h"
#include "system_state.h"
#include "wifi_station.h"
#include "../../receive/main/ThreadSafeBoundedQueue.h"
#include "../../receive/main/safe_thread.h"

static const char *TAG = "data_relay";
using DataQueue = ThreadSafeBoundedQueue<std::vector<uint8_t>>;
// 静态队列按值持有数据；满时丢新包，网络重建不关闭或清空队列。
static DataQueue uart_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);
static DataQueue udp_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);

// 锁保护已应用目标和 socket 生命周期；嵌套时先取此锁，再取系统状态锁。
static std::mutex endpoint_mutex;
static struct sockaddr_in target = {};
// 事件编号逐条保存；满时丢新事件，不覆盖待处理事件。
static ThreadSafeBoundedQueue<uint8_t> event_queue(
    10, ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);
static SafeThread event_thread;
static int active_socket = -1;
static SafeThread uart_receive_thread;
static SafeThread udp_receive_thread;
static SafeThread uart_send_thread;

static bool wifi_ready(void)
{
    system_state_lock();
    const bool ready = system_state_get()->wifi_has_ip;
    system_state_unlock();
    return ready;
}

extern "C" uint16_t data_relay_local_port(void)
{
    system_state_lock();
    const uint16_t port = system_state_get()->local_port;
    system_state_unlock();
    return port;
}

extern "C" bool data_relay_uart_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UART_UDP_SIZE) {
        return false;
    }
    return uart_data_queue.push(std::vector<uint8_t>(data, data + length));
}

extern "C" bool data_relay_udp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UDP_UART_SIZE) {
        return false;
    }
    return udp_data_queue.push(std::vector<uint8_t>(data, data + length));
}

static void uart_receive_task(void)
{
    std::vector<uint8_t> packet;
    while (uart_receive_thread.isRunning()) {
        // 有限等待保证停止请求在空队列时也能生效；在途包成功前不再取下一包。
        if (!uart_data_queue.timed_pop(packet, 20)) {
            continue;
        }
        bool submitted = false;
        std::lock_guard<std::mutex> lock(endpoint_mutex);
        if (active_socket >= 0 && target.sin_port && target.sin_addr.s_addr) {
            // 与接收端当前实现保持一致，发送原始 UDP；失败保留本包并读取最新目标重试。
            submitted = sendto(active_socket, packet.data(), packet.size(), MSG_DONTWAIT,
                                reinterpret_cast<const struct sockaddr *>(&target), sizeof(target)) ==
                        static_cast<ssize_t>(packet.size());
        }
        SafeThread::msDelay(20);
    }
}

static void uart_send_task(void)
{
    std::vector<uint8_t> packet;
    while (uart_send_thread.isRunning()) {
        if (!udp_data_queue.timed_pop(packet, 20)) {
            continue;
        }
        size_t offset = 0;
        while (uart_send_thread.isRunning() && offset < packet.size()) {
            size_t written = 0;
            const esp_err_t err = transmit_uart_send(packet.data() + offset, packet.size() - offset, &written);
            // 只续传实际未发送的后缀；无进展时也延时，避免异常驱动造成忙循环。
            offset += written;
            if (err != ESP_OK || written == 0) {
                SafeThread::msDelay(20);
            }
        }
    }
}

static int udp_init(uint16_t &selected_port)
{
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }
    struct sockaddr_in local = {};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    bool bound = false;
    // 重建优先复用端口；冲突时在四位数范围内重选，绑定成功才发布。
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        if (selected_port == 0) {
            selected_port = static_cast<uint16_t>(1000 + esp_random() % 9000);
        }
        local.sin_port = htons(selected_port);
        if (bind(sock, reinterpret_cast<const struct sockaddr *>(&local), sizeof(local)) == 0) {
            bound = true;
            break;
        }
        if (errno != EADDRINUSE) {
            break;
        }
        selected_port = 0;
    }
    const int flags = fcntl(sock, F_GETFL, 0);
    if (!bound || sock >= FD_SETSIZE || flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static void udp_receive_task(void)
{
    uint16_t selected_port = 0;
    while (udp_receive_thread.isRunning()) {
        // STA 驱动初始化不等于已经联网，取得 IP 后才创建 socket 并发布监听端口。
        if (!wifi_ready()) {
            SafeThread::msDelay(20);
            continue;
        }
        const int sock = udp_init(selected_port);
        if (sock < 0) {
            SafeThread::msDelay(100);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(endpoint_mutex);
            active_socket = sock;
            system_state_lock();
            system_state_t *state = system_state_get();
            state->local_port = selected_port;
            system_state_unlock();
        }
        ESP_LOGI(TAG, "UDP listening on %u", static_cast<unsigned>(selected_port));
        while (udp_receive_thread.isRunning() && wifi_ready()) {
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(sock, &reads);
            // 有限等待同时响应停止和 Wi-Fi 断开，收发仍共用实际对外公布的 socket。
            struct timeval timeout = {0, 20000};
            const int ready = select(sock + 1, &reads, nullptr, nullptr, &timeout);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ESP_LOGW(TAG, "UDP select failed: %d", errno);
                break;
            }
            if (ready == 0 || !FD_ISSET(sock, &reads)) {
                continue;
            }
            // 多读一字节识别超长报文，不把被截断的报文当作有效数据发送给 UART。
            uint8_t data[TRANSMIT_UDP_UART_SIZE + 1];
            struct sockaddr_in peer = {};
            socklen_t peer_length = sizeof(peer);
            const ssize_t length = recvfrom(sock, data, sizeof(data), 0,
                                           reinterpret_cast<struct sockaddr *>(&peer), &peer_length);
            if (length > 0 && length <= TRANSMIT_UDP_UART_SIZE) {
                std::lock_guard<std::mutex> lock(endpoint_mutex);
                if (target.sin_port && peer.sin_port == target.sin_port &&
                    peer.sin_addr.s_addr == target.sin_addr.s_addr) {
                    // 裸 UDP 无窗口背压；满时丢新包，不阻塞网络接收。
                    data_relay_udp_push(data, static_cast<size_t>(length));
                }
            } else if (length < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(endpoint_mutex);
            system_state_lock();
            system_state_get()->local_port = 0;
            system_state_unlock();
            active_socket = -1;
            close(sock);
        }
        SafeThread::msDelay(100);
    }
}

extern "C" esp_err_t data_relay_udp_start(const char *target_ip, uint16_t port)
{
    struct sockaddr_in destination = {};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(port);
    if (target_ip == nullptr || port == 0 || inet_pton(AF_INET, target_ip, &destination.sin_addr) != 1 ||
        destination.sin_addr.s_addr == htonl(INADDR_ANY)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(endpoint_mutex);
    target = destination;
    system_state_lock();
    inet_ntop(AF_INET, &destination.sin_addr, system_state_get()->remote_ip, sizeof(system_state_get()->remote_ip));
    system_state_get()->remote_port = port;
    system_state_unlock();
    return ESP_OK;
}

// =======================================================================================================

extern "C" bool data_relay_event_push(uint8_t event)
{
    return event_queue.push(event);
}

static void handle_start_sta(void)
{
    char ssid[TRANSMIT_WIFI_SSID_MAX_LEN + 1];
    char pass[TRANSMIT_WIFI_PASSWORD_MAX_LEN + 1];
    system_state_lock();
    memcpy(ssid, system_state_get()->ssid, sizeof(ssid));
    memcpy(pass, system_state_get()->pass, sizeof(pass));
    system_state_unlock();
    const esp_err_t err = transmit_wifi_start(ssid, pass);
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK) ESP_LOGW(TAG, "STA connection request failed: %s", esp_err_to_name(err));
}

static void event_task(void)
{
    uint8_t event = 0;
    while (event_thread.isRunning()) {
        if (!event_queue.timed_pop(event, 20)) continue;
        // 固定事件在此分发；业务操作读取全局状态快照，不依赖生产者的缓冲区。
        switch (event) {
        case TRANSMIT_EVENT_SEND_ENDPOINT:
            break;
        case TRANSMIT_EVENT_UART_CONFIG_RECEIVED:
            break;
        case TRANSMIT_EVENT_START_UDP:
            break;
        case TRANSMIT_EVENT_WIFI_STA:
            handle_start_sta();
            break;
        default:
            break;
        }
    }
}

extern "C" esp_err_t data_relay_init(void)
{
    // 与 UART 一样只在 app_main 串行初始化一次；已启动时不替换线程回调。
    if (uart_receive_thread.isRunning() && udp_receive_thread.isRunning() && uart_send_thread.isRunning() && event_thread.isRunning()) {
        return ESP_OK;
    }
    event_thread.set_callback(event_task);
    uart_receive_thread.set_callback(uart_receive_task);
    udp_receive_thread.set_callback(udp_receive_task);
    uart_send_thread.set_callback(uart_send_task);

    // UDP 接收含 1025 字节栈缓冲，通过 start 直接设置线程栈预算。
    event_thread.start("transmit_event", true, 5120);
    uart_receive_thread.start("uart_receive", true, 5120);
    udp_receive_thread.start("udp_receive", true, 5120);
    uart_send_thread.start("uart_send", true, 5120);
    return ESP_OK;
}
