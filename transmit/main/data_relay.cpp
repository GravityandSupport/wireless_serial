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

/* 转发链路诊断：统一 [LINK] 前缀标记 UART↔UDP 各节点，只打印前 8 字节预览，
 * 便于现场确认数据在哪一环被丢弃；排查完成后可按需调低或移除这些日志。 */
static void link_hex_head(const uint8_t *data, size_t length, char *out, size_t out_size)
{
    size_t pos = 0;
    const size_t count = length < 8 ? length : 8;
    for (size_t i = 0; i < count && pos + 4 < out_size; ++i) {
        pos += static_cast<size_t>(snprintf(out + pos, out_size - pos, "%02X ", data[i]));
    }
    out[pos] = '\0';
}
// 静态队列按值持有数据；满时丢新包，网络重建不关闭或清空队列。
static DataQueue uart_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);
static DataQueue udp_data_queue(TRANSMIT_FORWARD_QUEUE_COUNT, DataQueue::FullPolicy::Drop);

// 事件队列只保存单字节事件编号，与转发数据包队列区分；满时丢新事件，不覆盖待处理事件。
static ThreadSafeBoundedQueue<uint8_t> event_queue(10, ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);

static SafeThread event_thread;
static SafeThread uart_receive_thread;
static SafeThread udp_receive_thread;
static SafeThread uart_send_thread;

// =======================================================================================================

extern "C" bool data_relay_uart_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UART_UDP_SIZE) {
        ESP_LOGW(TAG, "[LINK] UART->UDP push REJECT len=%u", (unsigned)length);
        return false;
    }
    const bool queued = uart_data_queue.push(std::vector<uint8_t>(data, data + length));
    char head[32];
    link_hex_head(data, length, head, sizeof(head));
    ESP_LOGI(TAG, "[LINK] UART->UDP push %s len=%u q=%u head=%s",
             queued ? "OK" : "DROP", (unsigned)length, (unsigned)uart_data_queue.size(), head);
    return queued;
}


static void uart_receive_task(int sock, struct sockaddr_in destination)
{
    // 重建线程前会等待旧线程退出；静态在途包只由本线程访问，重建时保留。
    static std::vector<uint8_t> packet;
    while (uart_receive_thread.isRunning()) {
        packet.clear();
        if (!uart_data_queue.timed_pop(packet, 20)) {continue;}
        char dest_ip[16] = "0.0.0.0";
        inet_ntop(AF_INET, &destination.sin_addr, dest_ip, sizeof(dest_ip));
        char head[32];
        link_hex_head(packet.data(), packet.size(), head, sizeof(head));
        if (sendto(sock, packet.data(), packet.size(), MSG_DONTWAIT, reinterpret_cast<const struct sockaddr *>(&destination), sizeof(destination)) 
                == static_cast<ssize_t>(packet.size())) {
            ESP_LOGI(TAG, "[LINK] UART->UDP sendto OK len=%u -> %s:%u head=%s",
                     (unsigned)packet.size(), dest_ip, (unsigned)ntohs(destination.sin_port), head);
        } else {
            ESP_LOGW(TAG, "[LINK] UART->UDP sendto FAIL len=%u -> %s:%u errno=%d",
                     (unsigned)packet.size(), dest_ip, (unsigned)ntohs(destination.sin_port), errno);
            SafeThread::msDelay(20);
        }
    }
}

// =======================================================================================================

extern "C" bool data_relay_udp_push(const uint8_t *data, size_t length)
{
    if (data == nullptr || length == 0 || length > TRANSMIT_UDP_UART_SIZE) {
        ESP_LOGW(TAG, "[LINK] UDP->UART push REJECT len=%u", (unsigned)length);
        return false;
    }
    const bool queued = udp_data_queue.push(std::vector<uint8_t>(data, data + length));
    char head[32];
    link_hex_head(data, length, head, sizeof(head));
    ESP_LOGI(TAG, "[LINK] UDP->UART push %s len=%u q=%u head=%s",
             queued ? "OK" : "DROP", (unsigned)length, (unsigned)udp_data_queue.size(), head);
    return queued;
}

static void uart_send_task(void)
{
    std::vector<uint8_t> packet;
    while (uart_send_thread.isRunning()) {
        if (!udp_data_queue.timed_pop(packet, 20)) {
            continue;
        }
        char head[32];
        link_hex_head(packet.data(), packet.size(), head, sizeof(head));
        ESP_LOGI(TAG, "[LINK] UDP->UART pop len=%u head=%s", (unsigned)packet.size(), head);
        size_t written = 0;
        const esp_err_t err = transmit_uart_send(packet.data(), packet.size(), &written);
        ESP_LOGI(TAG, "[LINK] UDP->UART write %s written=%u/%u err=%s",
                 err == ESP_OK ? "OK" : "FAIL", (unsigned)written, (unsigned)packet.size(), esp_err_to_name(err));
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
        if (length <= 0) {
            ESP_LOGW(TAG, "[LINK] UDP->UART recv FAIL len=%d errno=%d", (int)length, errno);
            continue;
        }
        char peer_ip[16] = "0.0.0.0";
        char dest_ip[16] = "0.0.0.0";
        inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        inet_ntop(AF_INET, &destination.sin_addr, dest_ip, sizeof(dest_ip));
        const bool peer_ok = peer.sin_port == destination.sin_port && peer.sin_addr.s_addr == destination.sin_addr.s_addr;
        const bool len_ok = length <= TRANSMIT_UDP_UART_SIZE;
        if (!peer_ok || !len_ok) {
            ESP_LOGW(TAG, "[LINK] UDP->UART recv DROP len=%d reason=%s peer=%s:%u expect=%s:%u",
                     (int)length, !peer_ok ? "peer_mismatch" : "len_invalid",
                     peer_ip, (unsigned)ntohs(peer.sin_port), dest_ip, (unsigned)ntohs(destination.sin_port));
            continue;
        }
        // 多读一字节识别超长报文；仅接收配置的对端，队列满时丢新包。
        char head[32];
        link_hex_head(data.data(), static_cast<size_t>(length), head, sizeof(head));
        ESP_LOGI(TAG, "[LINK] UDP->UART recv OK len=%d from=%s:%u head=%s",
                 (int)length, peer_ip, (unsigned)ntohs(peer.sin_port), head);
        data_relay_udp_push(data.data(), static_cast<size_t>(length));
    }
}

// =======================================================================================================

extern "C" bool data_relay_event_push(uint8_t event)
{
    const bool queued = event_queue.push(event);
    if (!queued) ESP_LOGW(TAG, "[状态] 业务事件投递失败，event=%u，队列已满或关闭", event);
    return queued;
}

static void handle_start_sta(void)
{
    char ssid[TRANSMIT_WIFI_SSID_MAX_LEN + 1];
    char pass[TRANSMIT_WIFI_PASSWORD_MAX_LEN + 1];
    system_state_lock();
    memcpy(ssid, system_state_get()->ssid, sizeof(ssid));
    memcpy(pass, system_state_get()->pass, sizeof(pass));
    system_state_unlock();
    ESP_LOGI(TAG, "[状态] 开始处理 STA 连接事件");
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
    else ESP_LOGI(TAG, "[状态] UART 配置请求处理成功，baud=%lu data=%u stop_cdc=%u parity_cdc=%u",
                  (unsigned long)baud_rate, data_bits, stop_bits, parity);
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
    if (inet_pton(AF_INET, local_ip, &ip) != 1 || ip.s_addr == htonl(INADDR_ANY)) {
        ESP_LOGW(TAG, "[状态] 端点上报暂停：本地 IP 尚未有效，IP=%s port=%u，等待后续事件", local_ip, port);
        return;
    }
    ESP_LOGI(TAG, "[状态] 开始上报本地端点 %s:%u，先发送 IPv4", local_ip, port);
    uint8_t data[4];
    memcpy(data, &ip.s_addr, sizeof(data));
    // 普通事件线程直接发送并等待；IP 确认成功后才发送端口，不在 NimBLE 回调阻塞。
    if (!transmit_config_write(BLE_CONFIG_FUNC_IPV4, data, sizeof(data))) {
        ESP_LOGW(TAG, "IPv4 indication failed");
        return;
    }
    data[0] = 0;
    ESP_LOGI(TAG, "[状态] 本地 IPv4 已获确认，开始上报端口 %u", port);
    data[1] = 0;
    data[2] = static_cast<uint8_t>(port >> 8);
    data[3] = static_cast<uint8_t>(port);
    if (!transmit_config_write(BLE_CONFIG_FUNC_UDP_PORT, data, sizeof(data))) {
        ESP_LOGW(TAG, "Port indication failed");
        return;
    }
    ESP_LOGI(TAG, "[状态] 本地 IP 和端口均已获确认，准备投递 UDP 启动事件");
    if (!data_relay_event_push(TRANSMIT_EVENT_START_UDP)) {
        ESP_LOGW(TAG, "UDP start event queue full");
    }
}

static void handle_start_udp(void)
{
    static int sock = -1;

    ESP_LOGI(TAG, "[状态] 开始处理 UDP 启动事件，等待旧 I/O 线程退出，旧 fd=%d", sock);
    uart_receive_thread.stop(true);
    udp_receive_thread.stop(true);
    ESP_LOGI(TAG, "[状态] 旧 UDP I/O 线程已退出");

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
        destination.sin_addr.s_addr == htonl(INADDR_ANY)) {
        ESP_LOGW(TAG, "[状态] UDP 启动暂停：端点参数未齐，本地端口=%u 对端=%s:%u", local_port, remote_ip, remote_port);
        return;
    }
    ESP_LOGI(TAG, "[状态] 正在创建并绑定 UDP，本地端口=%u 对端=%s:%u", local_port, remote_ip, remote_port);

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
        ESP_LOGW(TAG, "[状态] UDP 绑定或配置失败，port=%u fd=%d errno=%d", local_port, sock, errno);
        close(sock);
        sock = -1;
        return;
    }

    uart_receive_thread.set_callback(uart_receive_task, sock, destination);
    ESP_LOGI(TAG, "[状态] UDP 绑定成功，fd=%d port=%u，准备启动 I/O 线程", sock, local_port);
    udp_receive_thread.set_callback(udp_receive_task, sock, destination);
    uart_receive_thread.start("uart_receive", true, 5120);
    udp_receive_thread.start("udp_receive", true, 5120);
    ESP_LOGI(TAG, "[LINK] UDP I/O 线程启动结果 bind=0.0.0.0:%u 期望对端=%s:%u UART->UDP=%u UDP接收=%u UDP->UART=%u",
             local_port, remote_ip, remote_port,
             uart_receive_thread.isRunning(), udp_receive_thread.isRunning(), uart_send_thread.isRunning());
}

static void event_task(void)
{
    uint8_t event = 0;
    while (event_thread.isRunning()) {
        if (!event_queue.timed_pop(event, 20)) continue;
        // 固定事件在此分发；业务操作读取全局状态快照，不依赖生产者的缓冲区。
        switch (event) {
        case TRANSMIT_EVENT_SEND_ENDPOINT:
            ESP_LOGI(TAG, "[状态] 事件出队：SEND_ENDPOINT");
            handle_send_endpoint();
            break;
        case TRANSMIT_EVENT_UART_CONFIG_RECEIVED:
            ESP_LOGI(TAG, "[状态] 事件出队：UART_CONFIG_RECEIVED");
            handle_uart_config_received();
            break;
        case TRANSMIT_EVENT_START_UDP:
            ESP_LOGI(TAG, "[状态] 事件出队：START_UDP");
            handle_start_udp();
            break;
        case TRANSMIT_EVENT_WIFI_STA:
            ESP_LOGI(TAG, "[状态] 事件出队：WIFI_STA");
            handle_start_sta();
            break;
        default:
            ESP_LOGW(TAG, "[状态] 未识别的业务事件，event=%u", event);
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
