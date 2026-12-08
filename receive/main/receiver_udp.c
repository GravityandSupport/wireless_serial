#include "receiver_udp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <sys/select.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "system_state.h"
#include "receiver_usb.h"
#include "esp_vfs_eventfd.h"

static const char *TAG = "receiver_udp";
#define UDP_RECEIVE_TASK_STACK_SIZE 4096
#define UDP_SEND_TASK_STACK_SIZE 4096
#define UDP_RECEIVE_DATA_COUNT 10 /* 环形缓冲槽位数，包含发送任务正在使用的槽位。 */
#define UDP_STOP_TIMEOUT_MS 1000 /* 启动前等待旧接收任务退出的最长时间。 */

typedef struct {
    uint8_t data[RECEIVER_UDP_BUFFER_SIZE];
    size_t length;
    bool use; /* true：待发送或发送中；仅发送完成后释放，不能被接收任务覆盖。 */
} udp_receive_data_context_t;

static pthread_mutex_t api_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t receive_stopped = PTHREAD_COND_INITIALIZER;
static int active_socket = -1;
static int exit_event_fd = -1; /* 与当前接收任务同生命周期，仅在 api_lock 保护下创建/关闭/写入。 */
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
            esp_err_t last_error = ESP_OK;
            for (;;) {
                size_t queued = 0;
                esp_err_t rc = receiver_usb_send_cdc(entry->data, length,
                                                    portMAX_DELAY, NULL);
                if (rc == ESP_OK) {
                    break;
                }
                if (rc != last_error) {
                    ESP_LOGW(TAG, "CDC send paused; rc=%s", esp_err_to_name(rc));
                }
                last_error = rc;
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
    int wake_fd = exit_event_fd;
    int max_fd = sock > wake_fd ? sock : wake_fd;
    bool ring_full_logged = false;

    for (;;) {
        /* select 会修改 fd_set 和 timeval，每一轮都需要重置。 */
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock, &read_fds);
        FD_SET(wake_fd, &read_fds);
        int ready = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (ready < 0) {
            int error = errno;
            if (error == EINTR) {
                continue;
            }
            ESP_LOGE(TAG, "select failed; errno=%d", error);
            break;
        }
        /* 退出事件优先于 UDP 数据，持续来包时也能立即结束等待和接收。 */
        if (FD_ISSET(wake_fd, &read_fds)) {
            uint64_t value;
            read(wake_fd, &value, sizeof(value));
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

    pthread_mutex_lock(&api_lock);
    close(sock);
    close(wake_fd);
    exit_event_fd = -1;
    system_state_lock();
    system_state_t *state = system_state_get();
    system_state_unlock();
    active_socket = -1;
    /* 先完成全部共享状态清理再广播；等待者在同一互斥锁下检查 active_socket。 */
    pthread_cond_broadcast(&receive_stopped);
    pthread_mutex_unlock(&api_lock);
    ESP_LOGW(TAG, "UDP receiver stopped");
    vTaskDelete(NULL);
}

/* 调用者持有 api_lock；条件等待会原子释放锁，使接收任务能够执行退出清理。 */
static esp_err_t udp_stop_locked(uint32_t timeout_ms)
{
    if (active_socket == -1) {
        return ESP_OK;
    }
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        return ESP_FAIL;
    }
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    while (active_socket != -1) {
        uint64_t value = 1;
        ssize_t written;
        do {
            written = write(exit_event_fd, &value, sizeof(value));
        } while (written < 0 && errno == EINTR); // 一直写，直接写结束事件成功
        if (written != (ssize_t)sizeof(value)) {
            return ESP_FAIL;
        }
        int error = pthread_cond_timedwait(&receive_stopped, &api_lock, &deadline);
        /* 广播/虚假唤醒不代表已经退出；并发启动者若创建了新任务，继续使用原总截止时间。 */
        if (active_socket == -1) {
            return ESP_OK;
        }
        if (error == ETIMEDOUT) {
            return ESP_ERR_TIMEOUT;
        }
        if (error != 0) {
            return ESP_FAIL;
        }
        struct timespec now;
        if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
            return ESP_FAIL;
        }
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

esp_err_t receiver_udp_stop(uint32_t timeout_ms)
{
    pthread_mutex_lock(&api_lock);
    esp_err_t rc = udp_stop_locked(timeout_ms);
    pthread_mutex_unlock(&api_lock);
    return rc;
}

esp_err_t receiver_udp_start(uint16_t port)
{
    if (port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&api_lock);
    /* 复用停止接口的实现，并持同一把锁进入创建阶段，避免并发 start 插入停止后的空窗。 */
    esp_err_t rc = udp_stop_locked(UDP_STOP_TIMEOUT_MS);
    if (rc != ESP_OK) {
        pthread_mutex_unlock(&api_lock);
        return rc;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed; errno=%d", errno);
        pthread_mutex_unlock(&api_lock);
        return ESP_FAIL;
    }
    /* 防止 select 就绪后的瞬时状态变化使 recvfrom 再次阻塞。 */
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE(TAG, "Failed to set nonblocking UDP socket; errno=%d", errno);
        close(sock);
        pthread_mutex_unlock(&api_lock);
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
        pthread_mutex_unlock(&api_lock);
        return ESP_FAIL;
    }
    esp_vfs_eventfd_config_t eventfd_config = ESP_VFS_EVENTD_CONFIG_DEFAULT();
    rc = esp_vfs_eventfd_register(&eventfd_config);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) { /* 已注册时直接复用全局 VFS。 */
        close(sock);
        pthread_mutex_unlock(&api_lock);
        return rc;
    }
    exit_event_fd = eventfd(0, 0);
    if (exit_event_fd < 0 || exit_event_fd >= FD_SETSIZE || sock >= FD_SETSIZE) {
        if (exit_event_fd >= 0) {
            close(exit_event_fd);
        }
        exit_event_fd = -1;
        close(sock);
        pthread_mutex_unlock(&api_lock);
        return ESP_FAIL;
    }
    /* 发送任务只创建一次，接收任务异常退出后仍负责排空旧数据；重启接收时不重置下标。
     * 发送优先级略高于接收，使空缓冲首次入队后可立即响应任务通知。
     */
    bool sender_created = false;
    if (udp_send_task_handle == NULL) {
        if (xTaskCreate(udp_send_task, "udp_cdc_send", UDP_SEND_TASK_STACK_SIZE, NULL,
                        6, &udp_send_task_handle) != pdPASS) {
            close(exit_event_fd);
            exit_event_fd = -1;
            close(sock);
            pthread_mutex_unlock(&api_lock);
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
        close(exit_event_fd);
        exit_event_fd = -1;
        close(sock);
        pthread_mutex_unlock(&api_lock);
        return ESP_ERR_NO_MEM;
    }
    active_socket = sock;
    ESP_LOGI(TAG, "UDP receiver started; listening on 0.0.0.0:%u", (unsigned)port);
    pthread_mutex_unlock(&api_lock);
    return ESP_OK;
}
