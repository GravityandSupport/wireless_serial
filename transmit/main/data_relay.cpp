#include "data_relay.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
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
#include "transmit_config.h"
#include "../../common/ble_config.h"
#include "../../receive/main/ThreadSafeBoundedQueue.h"
#include "../../receive/main/safe_thread.h"

static const char *TAG = "data_relay";
using DataQueue = ThreadSafeBoundedQueue<std::vector<uint8_t>>;
// 静态队列按值持有数据；满时丢新包，网络重建不关闭或清空队列。
static DataQueue uart_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);
static DataQueue udp_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);

// 事件编号逐条保存；满时丢新事件，不覆盖待处理事件。
static ThreadSafeBoundedQueue<uint8_t> event_queue(
    10, ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);
static SafeThread event_thread;
static SafeThread uart_receive_thread;
static SafeThread udp_receive_thread;
static SafeThread uart_send_thread;

// =======================================================================================================

extern "C" bool data_relay_uart_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UART_UDP_SIZE) {
        return false;
    }
    return uart_data_queue.push(std::vector<uint8_t>(data, data + length));
}


static void uart_receive_task(int sock, struct sockaddr_in destination)
{
    // 重建线程前会等待旧线程退出；静态在途包只由本线程访问，重建时保留。
    static std::vector<uint8_t> packet;
    while (uart_receive_thread.isRunning()) {
        packet.clear();
        if (!uart_data_queue.timed_pop(packet, 20)) {continue;}
        if (sendto(sock, packet.data(), packet.size(), MSG_DONTWAIT, reinterpret_cast<const struct sockaddr *>(&destination), sizeof(destination)) 
                == static_cast<ssize_t>(packet.size())) {
            
        } else {
            SafeThread::msDelay(20);
        }
    }
}

// =======================================================================================================

extern "C" bool data_relay_udp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UDP_UART_SIZE) {
        return false;
    }
    return udp_data_queue.push(std::vector<uint8_t>(data, data + length));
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

// =======================================================================================================

static void udp_receive_task(int sock, struct sockaddr_in destination)
{
    // 缓冲区在线程内一次分配，避免长期占用 1025 字节线程栈。
    std::vector<uint8_t> data(TRANSMIT_UDP_UART_SIZE + 1);
    while (udp_receive_thread.isRunning()) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(sock, &reads);
        struct timeval timeout = {0, 20000};
        const int ready = select(sock + 1, &reads, nullptr, nullptr, &timeout);
        if (ready < 0) {
            if (errno != EINTR) {
                ESP_LOGW(TAG, "UDP select failed: %d", errno);
                SafeThread::msDelay(20);
            }
            continue;
        }
        if (ready == 0 || !FD_ISSET(sock, &reads)) continue;
        struct sockaddr_in peer = {};
        socklen_t peer_length = sizeof(peer);
        const ssize_t length = recvfrom(sock, data.data(), data.size(), 0, reinterpret_cast<struct sockaddr *>(&peer), &peer_length);
        if (length > 0 && length <= TRANSMIT_UDP_UART_SIZE &&
            peer.sin_port == destination.sin_port && peer.sin_addr.s_addr == destination.sin_addr.s_addr) {
            // 多读一字节识别超长报文；仅接收配置的对端，队列满时丢新包。
            data_relay_udp_push(data.data(), static_cast<size_t>(length));
        }
    }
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

static void handle_uart_config_received(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    const uint32_t baud_rate = state->baud_rate;
    const uint8_t data_bits = state->data_bits;
    const uint8_t stop_bits = state->stop_bits;
    const uint8_t parity = state->parity;
    system_state_unlock();
    // 参数读取为同一快照；解锁后再等待 TX 排空和应用，避免阻塞后续 BLE 参数更新。
    const esp_err_t err = transmit_uart_request_config(baud_rate, data_bits, stop_bits, parity);
    if (err != ESP_OK) ESP_LOGW(TAG, "UART configuration request failed: %s", esp_err_to_name(err));
}

static void handle_send_endpoint(void)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    if (state->local_port == 0) state->local_port = static_cast<uint16_t>(1000 + esp_random() % 9000);
    const uint16_t port = state->local_port;
    char local_ip[16];
    memcpy(local_ip, state->local_ip, sizeof(local_ip));
    system_state_unlock();

    struct in_addr ip = {};
    if (inet_pton(AF_INET, local_ip, &ip) != 1 || ip.s_addr == htonl(INADDR_ANY)) return;
    uint8_t data[4];
    memcpy(data, &ip.s_addr, sizeof(data));
    // 普通事件线程直接发送并等待；IP 确认成功后才发送端口，不在 NimBLE 回调阻塞。
    if (!transmit_config_write(BLE_CONFIG_FUNC_IPV4, data, sizeof(data))) {
        ESP_LOGW(TAG, "IPv4 indication failed");
        return;
    }
    data[0] = 0;
    data[1] = 0;
    data[2] = static_cast<uint8_t>(port >> 8);
    data[3] = static_cast<uint8_t>(port);
    if (!transmit_config_write(BLE_CONFIG_FUNC_UDP_PORT, data, sizeof(data))) {
        ESP_LOGW(TAG, "Port indication failed");
        return;
    }
    if (!data_relay_event_push(TRANSMIT_EVENT_START_UDP)) {
        ESP_LOGW(TAG, "UDP start event queue full");
    }
}

static void handle_start_udp(void)
{
    static int sock = -1;

    uart_receive_thread.stop(true);
    udp_receive_thread.stop(true);

    if (sock >= 0) {
        close(sock);
        sock = -1;
    }

    system_state_lock();
    const uint16_t local_port = system_state_get()->local_port;
    const uint16_t remote_port = system_state_get()->remote_port;
    char remote_ip[16];
    memcpy(remote_ip, system_state_get()->remote_ip, sizeof(remote_ip));
    system_state_unlock();
    struct sockaddr_in destination = {};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(remote_port);
    // 两端参数可能分批到达；未收齐时保留队列，等待下一次启动事件。
    if (local_port == 0 || remote_port == 0 ||
        inet_pton(AF_INET, remote_ip, &destination.sin_addr) != 1 ||
        destination.sin_addr.s_addr == htonl(INADDR_ANY)) return;

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "UDP socket failed: %d", errno);
        return;
    }
    struct sockaddr_in local = {};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(local_port);
    const int flags = fcntl(sock, F_GETFL, 0);
    if (sock >= FD_SETSIZE || flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0 ||
        bind(sock, reinterpret_cast<const struct sockaddr *>(&local), sizeof(local)) < 0) {
        // 端口已通过 BLE 告知对端，绑定失败不能静默换端口。
        ESP_LOGW(TAG, "UDP bind/configuration failed: %d", errno);
        close(sock);
        sock = -1;
        return;
    }

    uart_receive_thread.set_callback(uart_receive_task, sock, destination);
    udp_receive_thread.set_callback(udp_receive_task, sock, destination);
    uart_receive_thread.start("uart_receive", true, 5120);
    udp_receive_thread.start("udp_receive", true, 5120);
}

static void event_task(void)
{
    uint8_t event = 0;
    while (event_thread.isRunning()) {
        if (!event_queue.timed_pop(event, 20)) continue;
        // 固定事件在此分发；业务操作读取全局状态快照，不依赖生产者的缓冲区。
        switch (event) {
        case TRANSMIT_EVENT_SEND_ENDPOINT:
            handle_send_endpoint();
            break;
        case TRANSMIT_EVENT_UART_CONFIG_RECEIVED:
            handle_uart_config_received();
            break;
        case TRANSMIT_EVENT_START_UDP:
            handle_start_udp();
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
    event_thread.set_callback(event_task);
    uart_send_thread.set_callback(uart_send_task);
    event_thread.start("transmit_event", true, 5120);
    uart_send_thread.start("uart_send", true, 5120);
    return ESP_OK;
}
