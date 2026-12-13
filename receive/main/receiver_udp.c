#include "receiver_udp.h"
#include "task_manager.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <pthread.h>
#include <sys/select.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "system_state.h"
#include "receiver_usb.h"
#include "esp_netif.h"
#include "esp_vfs_eventfd.h"

static const char *TAG = "receiver_udp";
#define UDP_RECEIVE_TASK_STACK_SIZE 4096
#define UDP_SEND_TASK_STACK_SIZE 4096
#define UDP_RECEIVE_DATA_COUNT 10 /* 环形缓冲槽位数，包含发送任务正在使用的槽位。 */
#define UDP_STOP_TIMEOUT_MS 1000 /* 启动前等待旧接收任务退出的最长时间。 */

typedef struct {
    uint8_t data[RECEIVER_UDP_BUFFER_SIZE];
    size_t length;
    size_t offset; /* UDP→CDC 已入队数量，错误/超时后只继续发送后缀。 */
    bool use; /* true：待发送或发送中；仅发送完成后释放，不能被接收任务覆盖。 */
} udp_receive_data_context_t;

static pthread_mutex_t lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t api_lock = PTHREAD_MUTEX_INITIALIZER;
static TaskContext_t *udp_receive_context;
static int active_socket = -1;
static int exit_event_fd = -1; 
static TaskHandle_t udp_send_task_handle;
static portMUX_TYPE udp_buffer_lock = portMUX_INITIALIZER_UNLOCKED;
static udp_receive_data_context_t udp_receive_data[UDP_RECEIVE_DATA_COUNT];
static size_t udp_write_index;
static size_t udp_read_index;
typedef struct {
    uint8_t data[RECEIVER_UDP_CDC_SLOT_SIZE];
    size_t length;
    bool use; /* 队列满时不覆盖待发送内容，只有 UDP 发送任务释放槽位。 */
} cdc_udp_slot_t;
static cdc_udp_slot_t cdc_udp_queue[RECEIVER_UDP_CDC_SLOT_COUNT];
static size_t cdc_udp_write_index;
static size_t cdc_udp_read_index;
static portMUX_TYPE cdc_udp_lock = portMUX_INITIALIZER_UNLOCKED;
static struct sockaddr_in send_to; 
static size_t udp_send_next_queue; /* 轮换两个独立队列，避免任一方向长期饥饿。 */
/* 单接收者、单发送者；接收临时缓冲及环形槽位放在静态 RAM，避免占用任务栈。 */
static uint8_t receive_buffer[RECEIVER_UDP_BUFFER_SIZE];

/* 仅接收任务调用，length 已由 recvfrom 保证在 1..RECEIVER_UDP_BUFFER_SIZE 内。
 * 严格只写下一个槽位，满时不跳号、不覆盖旧数据；发布数据后再通知发送任务。
 */
// 存储网络udp透传过来的数据，存储数据后唤醒 udp_send_task 函数，取 udp_receive_data 缓冲区数据
static bool udp_buffer_push(const uint8_t *data, size_t length)
{
    bool stored = false;
    portENTER_CRITICAL(&udp_buffer_lock);
    udp_receive_data_context_t *entry = &udp_receive_data[udp_write_index];
    if (!entry->use) {
        memcpy(entry->data, data, length);
        entry->length = length;
        entry->offset = 0;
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

// usb cdc 传过来的数据，要通过udp发送出去，存储在 cdc_udp_queue 缓冲区
bool receiver_udp_send_cdc(const uint8_t *data, size_t length)
{
    if (data == NULL || length == 0 || length > RECEIVER_UDP_CDC_SLOT_SIZE) {
        return false;
    }
    bool stored = false;
    portENTER_CRITICAL(&cdc_udp_lock);
    cdc_udp_slot_t *entry = &cdc_udp_queue[cdc_udp_write_index];
    if (!entry->use) {
        memcpy(entry->data, data, length);
        entry->length = length;
        entry->use = true;
        cdc_udp_write_index = (cdc_udp_write_index + 1) % RECEIVER_UDP_CDC_SLOT_COUNT;
        stored = true;
    }
    TaskHandle_t sender = udp_send_task_handle;
    portEXIT_CRITICAL(&cdc_udp_lock);
    /* 句柄发布后任务常驻。未发布时由启动流程补发通知。 */
    if (stored && sender != NULL) {
        xTaskNotifyGive(sender);
    }
    return stored;
}

void receiver_udp_refresh_remote(void)
{
    char ip[16];
    uint16_t port;
    system_state_lock();
    memcpy(ip, system_state_get()->remote_ip, sizeof(ip));
    port = system_state_get()->remote_port;
    system_state_unlock();
    ip[sizeof(ip) - 1] = 0;
    struct sockaddr_in destination = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (!ip[0] || inet_pton(AF_INET, ip, &destination.sin_addr) != 1)
        destination.sin_addr.s_addr = 0;
    pthread_mutex_lock(&api_lock);
    send_to = destination;
    pthread_mutex_unlock(&api_lock);
    if (udp_send_task_handle) xTaskNotifyGive(udp_send_task_handle);
}

/* 每轮每个方向最多服务一个槽位，避免其中一方长期占用发送任务。 */
static int udp_send_cdc_queue(void)
{
    portENTER_CRITICAL(&cdc_udp_lock);
    cdc_udp_slot_t *entry = &cdc_udp_queue[cdc_udp_read_index];
    bool pending = entry->use;
    portEXIT_CRITICAL(&cdc_udp_lock);
    if (!pending) return 0;
    /* socket 关闭也由 api_lock 保护，防止复制 fd 后它被关闭并复用给别的文件。 */
    pthread_mutex_lock(&api_lock);
    ssize_t sent = -1;
    if (active_socket >= 0 && send_to.sin_addr.s_addr && send_to.sin_port)
        sent = sendto(active_socket, entry->data, entry->length, 0,
                       (struct sockaddr *)&send_to, sizeof(send_to));
    pthread_mutex_unlock(&api_lock);
    bool completed = sent == (ssize_t)entry->length;
    if (completed) {
        portENTER_CRITICAL(&cdc_udp_lock);
        entry->use = false; entry->length = 0;
        cdc_udp_read_index = (cdc_udp_read_index + 1) % RECEIVER_UDP_CDC_SLOT_COUNT;
        portEXIT_CRITICAL(&cdc_udp_lock);
    }
    return completed ? 2 : 1;
}

static void udp_send_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            bool pending = false;
            bool progressed = false;
            for (size_t attempt = 0; attempt < 2; ++attempt) {
                size_t queue_id = (udp_send_next_queue + attempt) % 2;
                if (queue_id == 1) {
                    int result = udp_send_cdc_queue();
                    pending |= result != 0;
                    progressed |= result == 2;
                    continue;
                }
                portENTER_CRITICAL(&udp_buffer_lock);
                udp_receive_data_context_t *entry = &udp_receive_data[udp_read_index];
                bool used = entry->use;
                portEXIT_CRITICAL(&udp_buffer_lock);
                if (!used) continue;
                pending = true;
                size_t queued = 0;
                /* 有限等待让 CDC 未就绪时另一方向仍可发送；保留偏移，重试不重复数据。 */
                receiver_usb_send_cdc(entry->data + entry->offset, entry->length - entry->offset,
                                       pdMS_TO_TICKS(20), &queued);
                entry->offset += queued;
                progressed |= queued != 0;
                if (entry->offset == entry->length) {
                    portENTER_CRITICAL(&udp_buffer_lock);
                    entry->use = false; entry->length = 0; entry->offset = 0;
                    udp_read_index = (udp_read_index + 1) % UDP_RECEIVE_DATA_COUNT;
                    portEXIT_CRITICAL(&udp_buffer_lock);
                }
            }
            udp_send_next_queue = (udp_send_next_queue + 1) % 2;
            if (!pending) break;
            /* 非空持续重试；让出 CPU，避免断网/USB 忙时空转触发看门狗。 */
            if (!progressed) vTaskDelay(1);
        }
    }
}

static void udp_receive_task(TaskContext_t *task)
{
    int sock = (int)(intptr_t)task->arg;
    int wake_fd = exit_event_fd;
    int max_fd = sock > wake_fd ? sock : wake_fd;
    bool ring_full_logged = false;

    /* 首次调度前也可能收到停止请求，仍需执行下方统一资源清理。 */
    while (!Task_ShouldStop(task)) {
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
        /* 管理器保存退出请求，eventfd 唤醒阻塞的 select，两者配合协作退出。 */
        if (Task_ShouldStop(task)) {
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
    active_socket = -1;
    pthread_mutex_unlock(&api_lock);
    ESP_LOGW(TAG, "UDP receiver stopped");
    /* 返回后由任务管理器发布退出事件并删除任务，不能自行 vTaskDelete。 */
}

static esp_err_t udp_stop_locked(uint32_t timeout_ms)
{
    esp_err_t rc = ESP_OK;
    TaskContext_t *task = NULL;

    pthread_mutex_lock(&api_lock);
    task = udp_receive_context;
    if (task == NULL) {
        rc = ESP_OK;
        goto unlock;
    }
    if (Task_GetHandle(task) == xTaskGetCurrentTaskHandle()) {
        rc = ESP_ERR_INVALID_STATE; /* 不能等待自身退出。 */
        goto unlock;
    }
    if (!Task_RequestStop(task)) {
        rc = ESP_FAIL;
        goto unlock;
    }
    if (active_socket != -1) {
        uint64_t value = 1;
        ssize_t written;
        do {
            written = write(exit_event_fd, &value, sizeof(value));
        } while (written < 0 && errno == EINTR);
        if (written != (ssize_t)sizeof(value)) {
            rc = ESP_FAIL;
            goto unlock;
        }
    }
    pthread_mutex_unlock(&api_lock);
    bool stopped = Task_Join(task, timeout_ms);
    pthread_mutex_lock(&api_lock);
    if (!stopped) {
        rc = ESP_ERR_TIMEOUT; /* 不强删，保留上下文供后续 stop/start 继续等待并回收。 */
        goto unlock;
    }
    if (!Task_Destroy(task)) {
        rc = ESP_FAIL;
        goto unlock;
    }
    udp_receive_context = NULL;
    rc = ESP_OK;

unlock:
    pthread_mutex_unlock(&api_lock);
    return rc;
}

static esp_err_t udp_start_locked(uint16_t port)
{
    if (port == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int sock = -1;
    int wake_fd = -1;
    esp_err_t rc = udp_stop_locked(UDP_STOP_TIMEOUT_MS);
    if (rc != ESP_OK) {
        return rc;
    }
    pthread_mutex_lock(&api_lock);

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed; errno=%d", errno);
        rc = ESP_FAIL;
        goto cleanup;
    }
    /* 防止 select 就绪后的瞬时状态变化使 recvfrom 再次阻塞。 */
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGE(TAG, "Failed to set nonblocking UDP socket; errno=%d", errno);
        rc = ESP_FAIL;
        goto cleanup;
    }
    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ESP_LOGE(TAG, "bind failed; port=%u errno=%d", (unsigned)port, errno);
        rc = ESP_FAIL;
        goto cleanup;
    }

    char remote_ip[sizeof(((system_state_t *)0)->remote_ip)];
    uint16_t remote_port;
    system_state_lock();
    system_state_t *state = system_state_get();
    memcpy(remote_ip, state->remote_ip, sizeof(remote_ip));
    remote_port = state->remote_port;
    system_state_unlock();
    remote_ip[sizeof(remote_ip) - 1] = '\0';
    memset(&send_to, 0, sizeof(send_to));
    send_to.sin_family = AF_INET;
    send_to.sin_port = htons(remote_port);
    if (remote_ip[0] != '\0' && inet_pton(AF_INET, remote_ip, &send_to.sin_addr) != 1) {
        ESP_LOGW(TAG, "Invalid remote IPv4 address in system state: %s", remote_ip);
        send_to.sin_addr.s_addr = 0;
    }
    esp_vfs_eventfd_config_t eventfd_config = ESP_VFS_EVENTD_CONFIG_DEFAULT();
    rc = esp_vfs_eventfd_register(&eventfd_config);
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) { /* 已注册时复用全局 VFS。 */
        goto cleanup;
    }
    wake_fd = eventfd(0, 0);
    if (wake_fd < 0 || wake_fd >= FD_SETSIZE || sock >= FD_SETSIZE) {
        ESP_LOGE(TAG, "UDP descriptors unavailable; socket=%d eventfd=%d", sock, wake_fd);
        rc = ESP_FAIL;
        goto cleanup;
    }

    if (udp_send_task_handle == NULL) {
        TaskHandle_t sender;
        if (xTaskCreate(udp_send_task, "udp_cdc_send", UDP_SEND_TASK_STACK_SIZE, NULL,
                        6, &sender) != pdPASS) {
            rc = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        /* CDC 回调可同时读取句柄。发布后任务常驻，接收任务创建失败也保留它。 */
        portENTER_CRITICAL(&cdc_udp_lock);
        udp_send_task_handle = sender;
        portEXIT_CRITICAL(&cdc_udp_lock);
    }

    /* 接收任务可能立即运行，因此先发布供 select 使用的描述符。 */
    exit_event_fd = wake_fd;
    udp_receive_context = Task_Create("receiver_udp", UDP_RECEIVE_TASK_STACK_SIZE, 5,
                                      udp_receive_task, (void *)(intptr_t)sock);
    if (udp_receive_context == NULL) {
        exit_event_fd = -1;
        rc = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    active_socket = sock;
    ESP_LOGI(TAG, "UDP receiver started; listening on 0.0.0.0:%u, remote=%s:%u",
             (unsigned)port, remote_ip[0] ? remote_ip : "unset", (unsigned)remote_port);
    /* CDC 数据可在启动前入队，成功后补发通知。 */
    xTaskNotifyGive(udp_send_task_handle);
    rc = ESP_OK;
    goto unlock;

cleanup:
    /* 只释放本轮尚未交给接收任务的资源。 */
    if (wake_fd >= 0) {
        close(wake_fd);
    }
    if (sock >= 0) {
        close(sock);
    }
unlock:
    pthread_mutex_unlock(&api_lock);
    return rc;
}

esp_err_t receiver_udp_stop(uint32_t timeout_ms)
{
    pthread_mutex_lock(&lifecycle_lock);
    esp_err_t rc = udp_stop_locked(timeout_ms);
    pthread_mutex_unlock(&lifecycle_lock);
    return rc;
}

esp_err_t receiver_udp_start(uint16_t port)
{
    pthread_mutex_lock(&lifecycle_lock);
    esp_err_t rc = udp_start_locked(port);
    pthread_mutex_unlock(&lifecycle_lock);
    return rc;
}
