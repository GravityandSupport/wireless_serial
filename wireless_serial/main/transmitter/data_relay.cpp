#include "data_relay.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>
#include <mutex>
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
#include "ble_config.h"
#include "ThreadSafeBoundedQueue.h"
#include "safe_thread.h"
#include "hid_ota_handler.h"
#include "usb_device.h"

static const char *TAG = "data_relay";
using DataQueue = ThreadSafeBoundedQueue<std::vector<uint8_t>>;
// 静态队列按值持有数据；满时丢新包，网络重建不关闭或清空队列。
static DataQueue uart_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);
static DataQueue udp_data_queue(100, DataQueue::FullPolicy::Drop);
// TCP 链路独立队列，与 UDP 二选一投递；容量与 UDP 侧对齐。
static DataQueue uart_tcp_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);
static DataQueue tcp_data_queue(100, DataQueue::FullPolicy::Drop);

// 事件队列只保存单字节事件编号，与转发数据包队列区分；满时丢新事件，不覆盖待处理事件。
static ThreadSafeBoundedQueue<uint8_t> event_queue(10, ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);

// HID 队列与接收端一致保留 10 条报告，每条最多 64 字节；满时丢弃新数据。
// 发送端 HID 仅承载 OTA 配置帧，帧率低、数据量小，该容量足够。
constexpr size_t HID_DATA_QUEUE_CAPACITY = 10;
static ThreadSafeBoundedQueue<std::vector<uint8_t>> hid_data_queue(
    HID_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

static SafeThread event_thread;
static SafeThread uart_receive_thread;
static SafeThread udp_receive_thread;
static SafeThread uart_send_thread;
static SafeThread tcp_receive_thread;   // TCP 客户端连接与接收
static SafeThread uart_tcp_send_thread; // UART→TCP 发送
static SafeThread tcp_uart_send_thread; // TCP→UART 发送
static SafeThread hid_receive_thread;   // HID 报告消费，仅处理 OTA 配置帧

// TCP 客户端仅维护一条到接收端服务端的连接；由 tcp_client_task 建立/关闭，
// 发送线程持同一把锁读取并发送，避免 socket 关闭后被复用导致向新连接误写旧数据。
static std::mutex tcp_client_mutex;
static int tcp_client_fd = -1;

// =======================================================================================================

extern "C" bool data_relay_uart_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UART_UDP_SIZE) {
        return false;
    }

    // 按当前中继模式只投递对应链路的发送队列；未启动链路的队列不再积压。
    // 系统状态锁只保护模式快照，短暂持锁不影响 UART 回调时序。
    system_state_lock();
    const uint8_t relay_mode = system_state_get()->relay_mode;
    system_state_unlock();
    const std::vector<uint8_t> packet(data, data + length);
    if (relay_mode == RELAY_MODE_UDP) {
        return uart_data_queue.push(packet);
    }
    // 默认 RELAY_MODE_TCP。
    return uart_tcp_queue.push(packet);
}

extern "C" bool transmit_relay_tcp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }
    return tcp_data_queue.push(std::vector<uint8_t>(data, data + length));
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

extern "C" bool transmit_relay_udp_push(const uint8_t *data, size_t length)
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
        transmit_uart_send(packet.data(), packet.size(), NULL);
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
            transmit_relay_udp_push(data.data(), static_cast<size_t>(length));
        }
    }
}

// =======================================================================================================

// UART→TCP 发送线程：参考接收端 cdc_tcp_send_task，非阻塞发送，短写时只续传后缀，
// 有限次重试后仍发不完则丢弃剩余；未连接服务端时直接丢弃当前数据。
static void uart_tcp_send_task(void)
{
    std::vector<uint8_t> data;
    constexpr uint32_t MAX_SEND_ATTEMPTS = 3;
    while (uart_tcp_send_thread.isRunning()) {
        data.clear();
        if (!uart_tcp_queue.timed_pop(data, 20)) {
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

// =======================================================================================================

// TCP→UART 发送线程：与 UDP 的 uart_send_task 共用发送流程，从 TCP 队列取数据写 UART。
static void tcp_uart_send_task(void)
{
    std::vector<uint8_t> packet;
    while (tcp_uart_send_thread.isRunning()) {
        if (!tcp_data_queue.timed_pop(packet, 20)) {
            continue;
        }
        transmit_uart_send(packet.data(), packet.size(), NULL);
    }
}

// =======================================================================================================

// 非阻塞建立 TCP 连接；成功返回已连接 socket（保持非阻塞），失败返回 -1 并回收句柄。
static int tcp_connect(const struct sockaddr_in &destination)
{
    const int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        return -1;
    }
    const int flags = fcntl(sock, F_GETFL, 0);
    if (sock >= FD_SETSIZE || flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(sock);
        return -1;
    }
    if (connect(sock, reinterpret_cast<const struct sockaddr *>(&destination), sizeof(destination)) < 0 &&
        errno != EINPROGRESS) {
        close(sock);
        return -1;
    }

    // 等待连接完成（含 EINPROGRESS 与直连成功两种路径），超时 1 秒后放弃本轮。
    fd_set writes;
    FD_ZERO(&writes);
    FD_SET(sock, &writes);
    struct timeval timeout = {1, 0};
    if (select(sock + 1, nullptr, &writes, nullptr, &timeout) <= 0) {
        close(sock);
        return -1;
    }
    int so_error = 0;
    socklen_t so_length = sizeof(so_error);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &so_length) < 0 || so_error != 0) {
        close(sock);
        return -1;
    }
    return sock;
}

// TCP 客户端接收线程：连接远端服务端并按 select + 整包读取入队，参考接收端 tcp_receive_task。
// 断开后自动重连；重连间隔 1 秒，服务端未就绪时持续退避等待。
static void tcp_client_task(struct in_addr remote_ip, uint16_t remote_port)
{
    // 缓冲区在线程内一次分配，避免长期占用 1024 字节线程栈。
    std::vector<uint8_t> data(TRANSMIT_UDP_UART_SIZE);
    int sock = -1;
    while (tcp_receive_thread.isRunning()) {
        if (sock < 0) {
            struct sockaddr_in destination = {};
            destination.sin_family = AF_INET;
            destination.sin_addr = remote_ip;
            destination.sin_port = htons(remote_port);
            sock = tcp_connect(destination);
            if (sock < 0) {
                // 服务端尚未就绪或网络不可达：退避后重试，保持线程可响应 stop。
                ESP_LOGW(TAG, "TCP connect failed; errno=%d retry in 1s", errno);
                SafeThread::msDelay(1000);
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(tcp_client_mutex);
                tcp_client_fd = sock;
            }
            ESP_LOGI(TAG, "TCP server connected; remote_port=%u", (unsigned)remote_port);
        }

        // select 会修改集合和超时值，每次等待前必须重新设置。
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock, &read_fds);
        struct timeval timeout = {};
        timeout.tv_usec = 200000;
        const int ready = select(sock + 1, &read_fds, nullptr, nullptr, &timeout);
        if (ready < 0) {
            SafeThread::msDelay(20);
            continue;
        }
        if (ready == 0) {
            continue;
        }

        // TCP 为字节流，无整包边界；读到多少入队多少，与接收端 TCP 路径一致。
        const ssize_t received = recv(sock, data.data(), data.size(), 0);
        if (received > 0) {
            transmit_relay_tcp_push(data.data(), static_cast<size_t>(received));
        } else if (received == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            // 对端关闭或连接出错：回收连接并回到重连等待状态。
            std::lock_guard<std::mutex> lk(tcp_client_mutex);
            if (tcp_client_fd == sock) {
                close(tcp_client_fd);
                tcp_client_fd = -1;
            }
            sock = -1;
            ESP_LOGI(TAG, "TCP server disconnected");
        }
    }

    // 线程退出时回收本线程建立的连接；transmit_relay_tcp_init 已先 stop 本线程再清理残留句柄。
    if (sock >= 0) {
        std::lock_guard<std::mutex> lk(tcp_client_mutex);
        if (tcp_client_fd == sock) {
            close(tcp_client_fd);
            tcp_client_fd = -1;
        }
    }
}

// =======================================================================================================

extern "C" bool transmit_relay_event_push(uint8_t event)
{
    return event_queue.push(event);
}

// =======================================================================================

// USB HID 回调经顶层 usb_device.c 按角色转发到本函数；复制整份报告入队，不保留回调缓冲区指针。
extern "C" bool transmit_relay_hid_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0) {
        return false;
    }
    return hid_data_queue.push(std::vector<uint8_t>(data, data + length));
}

// HID 消费线程框架照接收端 hid_receive_task 编写：同一套帧校验与功能码解析，
// 仅业务分支缩减为 OTA——发送端 HID/CDC 只用于固件升级配置通道。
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
        case RECEIVER_HID_FUNC_OTA:
            // OTA 帧统一交给顶层公共处理函数，内部完成校验、回复及完成重启。
            hid_ota_handle(sub_function_code, payload, data_length);
            break;
        default:
            // 发送端未定义其余 HID 功能码；不回复也不改变状态。
            break;
        }
    }
}

// =======================================================================================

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
    // 模式与端口事件同源；端口已上报，按中继模式只启动对应链路。
    system_state_lock();
    const uint8_t relay_mode = system_state_get()->relay_mode;
    system_state_unlock();
    if (relay_mode == RELAY_MODE_UDP) {
        if (!transmit_relay_event_push(TRANSMIT_EVENT_START_UDP)) {
            ESP_LOGW(TAG, "UDP start event queue full");
        }
    } else { // 默认 RELAY_MODE_TCP
        if (!transmit_relay_event_push(TRANSMIT_EVENT_START_TCP)) {
            ESP_LOGW(TAG, "TCP start event queue full");
        }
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

static void handle_start_tcp(void)
{
    system_state_lock();
    const uint16_t remote_port = system_state_get()->remote_port;
    char remote_ip[16];
    memcpy(remote_ip, system_state_get()->remote_ip, sizeof(remote_ip));
    system_state_unlock();
    remote_ip[sizeof(remote_ip) - 1] = '\0';

    ESP_LOGI(TAG, "Start TCP client; remote=%s:%u", remote_ip, (unsigned)remote_port);
    /* 客户端连接远端服务端；两端参数可能分批到达，未收齐时本次初始化失败，
     * 等待下一次启动事件。初始化会等待旧线程退出，不能持有状态锁调用。 */
    if (!transmit_relay_tcp_init(remote_ip, remote_port)) {
        ESP_LOGW(TAG, "TCP relay init failed; remote=%s:%u", remote_ip, (unsigned)remote_port);
    }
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
        case TRANSMIT_EVENT_START_TCP:
            handle_start_tcp();
            break;
        case TRANSMIT_EVENT_WIFI_STA:
            handle_start_sta();
            break;
        default:
            break;
        }
    }
}

extern "C" bool transmit_relay_tcp_init(const char *remote_ip, uint16_t remote_port)
{
    struct in_addr destination_ip = {};
    if (remote_ip == nullptr || remote_port == 0 ||
        inet_pton(AF_INET, remote_ip, &destination_ip) != 1 ||
        destination_ip.s_addr == htonl(INADDR_ANY)) {
        return false;
    }

    // 先停三条线程再清理连接句柄，避免 recv/send/select 访问已关闭或已复用的 socket。
    tcp_receive_thread.stop(true);
    uart_tcp_send_thread.stop(true);
    tcp_uart_send_thread.stop(true);

    {
        std::lock_guard<std::mutex> lk(tcp_client_mutex);
        if (tcp_client_fd >= 0) {
            close(tcp_client_fd);
            tcp_client_fd = -1;
        }
    }

    // 清空上次链路的残留数据，避免新连接建立后突发旧 UART/远端数据。
    uart_tcp_queue.open();
    tcp_data_queue.open();

    // 连接参数按值保存，调用返回后不依赖传入 IP 字符串的生命周期；
    // 实际 connect 由 tcp_client_task 异步执行并自动重连。
    tcp_receive_thread.set_callback(tcp_client_task, destination_ip, remote_port);
    uart_tcp_send_thread.set_callback(uart_tcp_send_task);
    tcp_uart_send_thread.set_callback(tcp_uart_send_task);
    tcp_receive_thread.start("tcp_client", true, 5120);
    uart_tcp_send_thread.start("uart_tcp_send", true, 5120);
    tcp_uart_send_thread.start("tcp_uart_send", true, 5120);

    ESP_LOGI(TAG, "TCP relay initialized; remote=%s:%u", remote_ip, (unsigned)remote_port);
    return true;
}

extern "C" esp_err_t transmit_relay_init(void)
{
    // 先等待旧线程退出，再替换回调并启动；保留已有队列内容。
    hid_receive_thread.stop(true);
    event_thread.stop(true);

    // HID 消费线程必须在 usb_device_init 启用 USB 前就绪，确保首条 OTA 命令可被处理。
    hid_receive_thread.set_callback(hid_receive_task);
    hid_receive_thread.start("hid_receive");

    event_thread.set_callback(event_task);
    uart_send_thread.set_callback(uart_send_task);
    event_thread.start("transmit_event", true, 5120);
    uart_send_thread.start("uart_send", true, 5120);
    return ESP_OK;
}
