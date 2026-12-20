#include "data_relay.h"

#include <vector>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "esp_log.h"
#include "lwip/sockets.h"

#include "ThreadSafeBoundedQueue.h"
#include "safe_thread.h"

#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "receiver_def.h"
#include "receiver_events.h"
#include "system_state.h"
#include "receiver_connect.h"
#include "receiver_send.h"

extern "C" {
#include "receiver_usb.h"
}

// 这个尽量大一点，因为cdc一次只有64个字节，大数据到来时队列上限低容易丢数据
constexpr size_t CDC_DATA_QUEUE_CAPACITY = 40; 
ThreadSafeBoundedQueue<std::vector<uint8_t>> cdc_data_queue(
    CDC_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// 队列保存 UDP 接收数据及本地待发给主机的数据；网络收包上限保持 1024 字节。
constexpr size_t UDP_DATA_QUEUE_CAPACITY = 15;
constexpr size_t UDP_DATA_MAX_SIZE = 1024;
ThreadSafeBoundedQueue<std::vector<uint8_t>> udp_data_queue(
    UDP_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// HID 队列保留 6 条报告，每条最多 64 字节；队列满时丢弃新数据。
constexpr size_t HID_DATA_QUEUE_CAPACITY = 10;
ThreadSafeBoundedQueue<std::vector<uint8_t>> hid_data_queue(
    HID_DATA_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<std::vector<uint8_t>>::FullPolicy::Drop);

// 事件按编号逐条保存；队列满时丢新事件，不覆盖尚未处理的事件。
constexpr size_t EVENT_QUEUE_CAPACITY = 10;
ThreadSafeBoundedQueue<uint8_t> event_queue(
    EVENT_QUEUE_CAPACITY,
    ThreadSafeBoundedQueue<uint8_t>::FullPolicy::Drop);

SafeThread cdc_receive_thread;
SafeThread udp_receive_thread;
SafeThread cdc_send_thread;
SafeThread hid_receive_thread;
SafeThread event_thread;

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
                const esp_err_t rc = receiver_events_post(RECEIVER_EVENT_SCAN_BLE);
                if (rc != ESP_OK) {
                    ESP_LOGW("data_relay", "Scan event post failed; rc=%s", esp_err_to_name(rc));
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

                // 先完整保存地址再解锁投递；事件位会合并，处理时读取最新待连接地址。
                const esp_err_t rc = receiver_events_post(RECEIVER_EVENT_CONNECT_BLE);
                if (rc != ESP_OK) {
                    ESP_LOGW("data_relay", "Connection event post failed; rc=%s", esp_err_to_name(rc));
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

    return cdc_data_queue.push(std::vector<uint8_t>(data, data + length));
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

// =====================================================================================

static void udp_receive_task(int sockfd)
{
    uint8_t buffer[UDP_DATA_MAX_SIZE];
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

        const ssize_t received = recvfrom(sockfd, buffer, sizeof(buffer), 0, nullptr, nullptr);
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
        data_relay_udp_push(buffer, static_cast<size_t>(received));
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

static void cdc_send_task(void)
{
    std::vector<uint8_t> data;
    while (cdc_send_thread.isRunning()) {
        data.clear();
        if (!udp_data_queue.timed_pop(data, 20)) {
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

// =====================================================================================

static void handle_write_cccd(void)
{
    system_state_lock();
    const system_state_t *state = system_state_get();
    const uint16_t connection = state->ble_conn_handle;
    const uint16_t cccd = state->ble_config_cccd_handle;
    system_state_unlock();
    if (connection == BLE_HS_CONN_HANDLE_NONE || cccd == 0) {
        return;
    }

    // CCCD 使用 ATT 小端 0x0002；只在事件线程中等待确认，不持有系统状态锁。
    const uint8_t enable[] = {2, 0};
    const bool sent = receiver_ble_send_data(cccd, enable, sizeof(enable));

    if (sent) {
        receiver_events_post(RECEIVER_EVENT_BLE_READY);
        send_connection_status(RECEIVER_HID_CONNECT_SUCCESS);
    } else {
        send_connection_status(RECEIVER_HID_CONNECT_FAILED);
        const int rc = ble_gap_terminate(connection, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) {
            ESP_LOGW("data_relay", "CCCD write failed; terminate failed; handle=%u rc=%d", (unsigned)connection, rc);
        }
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
        case RECEIVER_EVENT_WRITE_CCCD:
            handle_write_cccd();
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
    
    udp_receive_thread.start("udp_receive");
    cdc_receive_thread.start("cdc_receive");
    cdc_send_thread.start("cdc_send");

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
    event_thread.start("receiver_event");
}
