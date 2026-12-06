#include "receiver_udp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/lock.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "system_state.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"

static const char *TAG = "receiver_udp";
#define UDP_RECEIVE_TASK_STACK_SIZE 4096
#define UDP_SEND_TASK_STACK_SIZE 4096
#define UDP_RECEIVE_DATA_COUNT 10 /* 环形缓冲槽位数，包含发送任务正在使用的槽位。 */

typedef struct {
    uint8_t data[RECEIVER_UDP_BUFFER_SIZE];
    size_t length;
    bool use; /* true：待发送或发送中；仅发送完成后释放，不能被接收任务覆盖。 */
} udp_receive_data_context_t;

static _lock_t api_lock;
static int active_socket = -1;
static uint16_t active_port;
static TaskHandle_t udp_send_task_handle;
static portMUX_TYPE udp_buffer_lock = portMUX_INITIALIZER_UNLOCKED;
static udp_receive_data_context_t udp_receive_data[UDP_RECEIVE_DATA_COUNT];
static size_t udp_write_index;
static size_t udp_read_index;
/* 单接收者、单发送者；接收临时缓冲及环形槽位放在静态 RAM，避免占用任务栈。 */
static uint8_t receive_buffer[RECEIVER_UDP_BUFFER_SIZE];

/* 仅接收任务调用，length 已由 recvfrom 保证在 1..RECEIVER_UDP_BUFFER_SIZE 内。
 * 严格只写下一个槽位，满时不跳号、不覆盖旧数据；发布数据后再通知发送任务。
 */
static bool udp_buffer_push(const uint8_t *data, size_t length)
{
    bool stored = false;
    portENTER_CRITICAL(&udp_buffer_lock);
    udp_receive_data_context_t *entry = &udp_receive_data[udp_write_index];
    if (!entry->use) {
        memcpy(entry->data, data, length);
        entry->length = length;
        entry->use = true;
        udp_write_index = (udp_write_index + 1) % UDP_RECEIVE_DATA_COUNT;
        stored = true;
    }
    portEXIT_CRITICAL(&udp_buffer_lock);
    if (stored) {
        xTaskNotifyGive(udp_send_task_handle);
    }
    return stored;
}

static void udp_send_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* 通知只负责唤醒，不作为数据数量：一次唤醒必须持续处理到环形缓冲为空。
         * 检查为空与下一次等待之间到达的通知会被保留，不会丢失唤醒。
         */
        for (;;) {
            portENTER_CRITICAL(&udp_buffer_lock);
            udp_receive_data_context_t *entry = &udp_receive_data[udp_read_index];
            if (!entry->use) {
                portEXIT_CRITICAL(&udp_buffer_lock);
                break;
            }
            size_t length = entry->length;
            portEXIT_CRITICAL(&udp_buffer_lock);

            /* use 保持 true，槽位在整个发送期间归本任务独占，无须持锁等待 USB。 */
            size_t offset = 0;
            esp_err_t last_error = ESP_OK;
            for (;;) {
                esp_err_t rc = ESP_ERR_INVALID_STATE;
                if (tud_ready()) {
                    if (offset < length) {
                        offset += tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0,
                                                             entry->data + offset, length - offset);
                    }
                    rc = tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
                    if (offset == length && rc == ESP_OK) {
                        break;
                    }
                }
                // 如果电脑上的串口助手没有打开，或者 USB 线被拔掉，tinyusb_cdcacm_write_flush 会返回 ESP_ERR_NOT_FINISHED
                if (rc != ESP_OK && rc != ESP_ERR_NOT_FINISHED && rc != last_error) {
                    ESP_LOGW(TAG, "CDC send paused; rc=%s queued=%u remaining=%u",
                             esp_err_to_name(rc), (unsigned)offset, (unsigned)(length - offset));
                }
                last_error = rc;
                /* 忙或未就绪时保留队头及偏移量，主动重试；不能等待下一包 UDP 才继续。
                 * 仅发送任务让出 CPU，接收任务可继续接收并填充其他槽位。
                 */
                vTaskDelay(1);
            }

            portENTER_CRITICAL(&udp_buffer_lock);
            entry->use = false;
            entry->length = 0;
            udp_read_index = (udp_read_index + 1) % UDP_RECEIVE_DATA_COUNT;
            portEXIT_CRITICAL(&udp_buffer_lock);
        }
    }
}

static void udp_receive_task(void *arg)
{
    int sock = (int)(intptr_t)arg;
    bool ring_full_logged = false;

    for (;;) {
        /* select 会修改 fd_set 和 timeval，每一轮都需要重置。 */
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock, &read_fds);
        struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
        int ready = select(sock + 1, &read_fds, NULL, NULL, &timeout);
        if (ready < 0) {
            int error = errno;
            if (error == EINTR) {
                continue;
            }
            ESP_LOGE(TAG, "select failed; errno=%d", error);
            break;
        }
        if (ready == 0 || !FD_ISSET(sock, &read_fds)) {
            continue;
        }

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t length = recvfrom(sock, receive_buffer, sizeof(receive_buffer), 0,
                                  (struct sockaddr *)&peer, &peer_len);
        if (length < 0) {
            int error = errno;
            if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) {
                continue;
            }
            ESP_LOGE(TAG, "recvfrom failed; errno=%d", error);
            break;
        }
        if (length == 0) {
            continue;
        }
        if (!udp_buffer_push(receive_buffer, (size_t)length)) {
            /* 不等待发送腾出位置；连续满缓冲只提示一次，避免日志拖慢 UDP 接收。 */
            if (!ring_full_logged) {
                ESP_LOGW(TAG, "UDP ring full; dropping new datagrams until space is available");
                ring_full_logged = true;
            }
            continue;
        }
        ring_full_logged = false;
        // char peer_ip[INET_ADDRSTRLEN];
        // const char *ip = inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        // ESP_LOGI(TAG, "Received %d bytes from %s:%u: %.*s", (int)length,
        //          ip != NULL ? ip : "unknown", (unsigned)ntohs(peer.sin_port),
        //          (int)length, receive_buffer);
    }

    _lock_acquire(&api_lock);
    close(sock);
    system_state_lock();
    system_state_t *state = system_state_get();
    if (state->local_port == active_port) {
        state->local_port = 0;
    }
    system_state_unlock();
    active_socket = -1;
    active_port = 0;
    _lock_release(&api_lock);
    ESP_LOGW(TAG, "UDP receiver stopped");
    vTaskDelete(NULL);
}

esp_err_t receiver_udp_start(uint16_t port)
{
    if (port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    _lock_acquire(&api_lock);
    if (active_socket >= 0) {
        esp_err_t rc = active_port == port ? ESP_OK : ESP_ERR_INVALID_STATE;
        _lock_release(&api_lock);
        return rc;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed; errno=%d", errno);
        _lock_release(&api_lock);
        return ESP_FAIL;
    }
    /* 防止 select 就绪后的瞬时状态变化使 recvfrom 再次阻塞。 */
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE(TAG, "Failed to set nonblocking UDP socket; errno=%d", errno);
        close(sock);
        _lock_release(&api_lock);
        return ESP_FAIL;
    }
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ESP_LOGE(TAG, "bind failed; port=%u errno=%d", (unsigned)port, errno);
        close(sock);
        _lock_release(&api_lock);
        return ESP_FAIL;
    }
    /* 发送任务只创建一次，接收任务异常退出后仍负责排空旧数据；重启接收时不重置下标。
     * 发送优先级略高于接收，使空缓冲首次入队后可立即响应任务通知。
     */
    bool sender_created = false;
    if (udp_send_task_handle == NULL) {
        if (xTaskCreate(udp_send_task, "udp_cdc_send", UDP_SEND_TASK_STACK_SIZE, NULL,
                        6, &udp_send_task_handle) != pdPASS) {
            close(sock);
            _lock_release(&api_lock);
            return ESP_ERR_NO_MEM;
        }
        sender_created = true;
    }
    if (xTaskCreate(udp_receive_task, "receiver_udp", UDP_RECEIVE_TASK_STACK_SIZE, (void *)(intptr_t)sock,
                    5, NULL) != pdPASS) {
        /* 尚未创建接收生产者，新建的发送任务只会等待通知，可安全回收。 */
        if (sender_created) {
            vTaskDelete(udp_send_task_handle);
            udp_send_task_handle = NULL;
        }
        close(sock);
        _lock_release(&api_lock);
        return ESP_ERR_NO_MEM;
    }
    active_socket = sock;
    active_port = port;
    ESP_LOGI(TAG, "UDP receiver started; listening on 0.0.0.0:%u", (unsigned)port);
    _lock_release(&api_lock);
    return ESP_OK;
}
