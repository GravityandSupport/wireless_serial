/* 主机回归测试：直接包含接收端实现，以可控的队列/socket/USB 后端检查错误恢复。
 * 不模拟 RTOS 调度和射频，不替代真机双向压力测试。由 run_receiver_udp_queue_test.py 编译。 */
#define _CRT_SECURE_NO_WARNINGS
#define TASK_MANAGER_H
#define RECEIVER_SYSTEM_STATE_H
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef intptr_t ssize_t;
typedef unsigned socklen_t;
typedef uint32_t TickType_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_NO_MEM 3
#define ESP_ERR_TIMEOUT 4
#define ESP_ERR_NOT_FINISHED 5
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define portMAX_DELAY UINT32_MAX
#define AF_INET 2
#define SOCK_DGRAM 2
#define IPPROTO_UDP 17
#define INADDR_ANY 0
#define O_NONBLOCK 4
#define F_GETFL 1
#define F_SETFL 2
#define FD_SETSIZE 64
typedef struct { uint64_t bits; } fd_set;
#define FD_ZERO(s) ((s)->bits = 0)
#define FD_SET(fd, s) ((s)->bits |= UINT64_C(1) << (fd))
#define FD_ISSET(fd, s) (((s)->bits & (UINT64_C(1) << (fd))) != 0)
struct in_addr { uint32_t s_addr; };
struct sockaddr { int family; };
struct sockaddr_in { int sin_family; uint16_t sin_port; struct in_addr sin_addr; };
static uint16_t htons(uint16_t n) { return (uint16_t)((n << 8) | (n >> 8)); }
#define ntohs htons
static uint32_t htonl(uint32_t n) { return n; }
static int inet_pton(int af, const char *ip, void *out) {
    (void)af;
    if (ip[0] == 0) return 0;
    ((struct in_addr *)out)->s_addr = 0x0104a8c0;
    return 1;
}
typedef struct { int held; } pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER {0}
static int pthread_mutex_lock(pthread_mutex_t *m) { assert(!m->held); m->held = 1; return 0; }
static int pthread_mutex_unlock(pthread_mutex_t *m) { assert(m->held); m->held = 0; return 0; }
static void mock_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }
#define ESP_LOGW(...) mock_log(__VA_ARGS__)
#define ESP_LOGE(...) mock_log(__VA_ARGS__)
#define ESP_LOGI(...) mock_log(__VA_ARGS__)

typedef struct { unsigned capacity, size, count, head; uint8_t *data; } TestQueue;
typedef TestQueue *QueueHandle_t;
typedef void *TaskHandle_t;
static unsigned queue_calls, task_calls, fail_queue_at, fail_task_at, live_queues, live_tasks;
static jmp_buf drained;
static void (*delay_hook)(void);
static unsigned delay_calls;
static QueueHandle_t xQueueCreate(unsigned count, unsigned size) {
    if (++queue_calls == fail_queue_at) return NULL;
    TestQueue *q = calloc(1, sizeof(*q)); assert(q);
    q->capacity = count; q->size = size; q->data = calloc(count, size); assert(q->data);
    ++live_queues; return q;
}
static void vQueueDelete(QueueHandle_t q) { assert(q); free(q->data); free(q); --live_queues; }
static int xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    assert(q && wait == 0);
    if (q->count == q->capacity) return 0;
    unsigned index = (q->head + q->count) % q->capacity;
    memcpy(q->data + index * q->size, item, q->size); ++q->count; return pdTRUE;
}
static int xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    assert(q && wait == portMAX_DELAY);
    if (!q->count) longjmp(drained, 1);
    memcpy(item, q->data + q->head * q->size, q->size);
    q->head = (q->head + 1) % q->capacity; --q->count; return pdTRUE;
}
static int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                       unsigned priority, TaskHandle_t *handle) {
    (void)fn; (void)name; assert(stack >= 4096 && arg && priority == 6);
    if (++task_calls == fail_task_at) return 0;
    ++live_tasks; if (handle) *handle = (void *)(uintptr_t)task_calls; return pdPASS;
}
static void vTaskDelete(TaskHandle_t handle) { assert(handle); --live_tasks; }
static void vTaskDelay(TickType_t ticks) { assert(ticks == 10); ++delay_calls; if (delay_hook) delay_hook(); }
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)99; }

typedef struct TaskContext TaskContext_t;
struct TaskContext { void *arg; bool stop, stopped; void (*fn)(TaskContext_t *); };
static TaskContext_t *Task_Create(const char *name, unsigned stack, unsigned priority,
                                  void (*fn)(TaskContext_t *), void *arg) {
    (void)name; (void)stack; (void)priority;
    TaskContext_t *task = calloc(1, sizeof(*task)); assert(task);
    task->fn = fn; task->arg = arg; return task;
}
static bool Task_ShouldStop(TaskContext_t *task) { return task->stop; }
static bool Task_RequestStop(TaskContext_t *task) { task->stop = true; return true; }
static bool join_timeout;
static bool Task_Join(TaskContext_t *task, uint32_t timeout) {
    (void)timeout;
    if (join_timeout) { join_timeout = false; return false; }
    if (!task->stopped) { task->fn(task); task->stopped = true; }
    return true;
}
static bool Task_Destroy(TaskContext_t *task) { assert(task->stopped); free(task); return true; }
static TaskHandle_t Task_GetHandle(TaskContext_t *task) { return task; }
typedef struct { char remote_ip[16]; uint16_t remote_port; } system_state_t;
static system_state_t state = {"192.168.4.2", 4567};
static void system_state_lock(void) {}
static void system_state_unlock(void) {}
static system_state_t *system_state_get(void) { return &state; }

typedef struct { int unused; } esp_vfs_eventfd_config_t;
#define ESP_VFS_EVENTD_CONFIG_DEFAULT() {0}
static esp_err_t esp_vfs_eventfd_register(const esp_vfs_eventfd_config_t *config) { (void)config; return ESP_OK; }
static int next_fd = 3;
static int socket(int af, int type, int protocol) { (void)af; (void)type; (void)protocol; return next_fd++; }
static int eventfd(int initial, int flags) { (void)initial; (void)flags; return next_fd++; }
static int fcntl(int fd, int cmd, ...) { (void)fd; (void)cmd; return 0; }
static int bind(int fd, const struct sockaddr *a, socklen_t n) { (void)fd; (void)a; (void)n; return 0; }
static int close(int fd) { assert(fd >= 0); return 0; }
static ssize_t read(int fd, void *buf, size_t n) { (void)fd; memset(buf, 0, n); return (ssize_t)n; }
static ssize_t write(int fd, const void *buf, size_t n) { (void)fd; (void)buf; return (ssize_t)n; }
static ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *a, socklen_t alen);
static ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *alen);
static int select(int nfds, fd_set *reads, void *writes, void *errors, void *timeout);
/* 传输适配层的受控替身；真实 KCP 算法另由 kcp_transport_test.c 覆盖。 */
#define KCP_TRANSPORT_H
#define SERIAL_KCP_MTU 1200
#define SERIAL_KCP_INTERVAL_MS 10
typedef struct { int unused; } ikcpcb;
static ikcpcb mock_kcp;
static unsigned kcp_read, kcp_count;
static uint8_t kcp_messages[32][4];
static ikcpcb *serial_kcp_create(void *user, int (*out)(const char *, int, ikcpcb *, void *)) {
    (void)user; (void)out; return &mock_kcp;
}
static bool serial_kcp_send(ikcpcb *, const void *, size_t);
static void ikcp_update(ikcpcb *kcp, uint32_t now) { (void)kcp; (void)now; }
static int ikcp_input(ikcpcb *kcp, const char *data, long length) {
    (void)kcp; assert(length == 4 && kcp_count < 32);
    memcpy(kcp_messages[kcp_count++], data, 4); return 0;
}
static int ikcp_peeksize(ikcpcb *kcp) { (void)kcp; return kcp_read < kcp_count ? 4 : -1; }
static int ikcp_recv(ikcpcb *kcp, char *data, int size) {
    (void)kcp; assert(size >= 4 && kcp_read < kcp_count);
    memcpy(data, kcp_messages[kcp_read++], 4); return 4;
}
static unsigned uxQueueSpacesAvailable(QueueHandle_t q) { return q->capacity - q->count; }
static int64_t esp_timer_get_time(void) { return 10000; }
struct timeval { long tv_sec, tv_usec; };
/* 包含生产实现，测试直接执行真实的队列入队、发送重试和接收任务生命周期分支。 */
#include "../receive/main/receiver_udp.c"

static unsigned send_attempts, sent_count;
static uint8_t sent[32][4];
static uint16_t send_ports[32];
static bool fail_first_send;
static ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *a, socklen_t alen) {
    (void)flags; (void)alen;
    assert(api_lock.held && fd == active_socket && n == 4);
    send_ports[send_attempts++] = ntohs(((const struct sockaddr_in *)a)->sin_port);
    if (fail_first_send) { fail_first_send = false; errno = EAGAIN; return -1; }
    memcpy(sent[sent_count++], buf, n); return (ssize_t)n;
}
static bool serial_kcp_send(ikcpcb *kcp, const void *data, size_t length) {
    (void)kcp;
    return sendto(active_socket, data, length, 0, (struct sockaddr *)&send_to, sizeof(send_to)) == (ssize_t)length;
}
static unsigned rx_count, rx_index;
static int select(int nfds, fd_set *reads, void *writes, void *errors, void *timeout) {
    (void)nfds; (void)writes; (void)errors; (void)timeout;
    FD_ZERO(reads);
    if (rx_index == rx_count) { udp_receive_context->stop = true; return 0; }
    FD_SET(active_socket, reads); return 1;
}
static ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *a, socklen_t *alen) {
    (void)fd; (void)n; (void)flags; (void)a; (void)alen;
    struct sockaddr_in *peer = (struct sockaddr_in *)a;
    peer->sin_addr = send_to.sin_addr; peer->sin_port = send_to.sin_port;
    uint8_t data[] = {(uint8_t)rx_index++, 0, '\r', '\n'};
    memcpy(buf, data, sizeof(data)); return sizeof(data);
}
static unsigned usb_calls, usb_size;
static size_t usb_lengths[32];
static uint8_t usb_data[128];
static bool usb_partial_script;
esp_err_t receiver_usb_send_cdc(const uint8_t *data, size_t length, TickType_t timeout, size_t *queued) {
    assert(timeout == 20 && queued);
    unsigned call = usb_calls++;
    usb_lengths[call] = length;
    size_t count = length;
    esp_err_t rc = ESP_OK;
    if (usb_partial_script) {
        if (call == 0) { count = 0; rc = ESP_ERR_INVALID_STATE; }
        if (call == 1) { count = 2; rc = ESP_ERR_TIMEOUT; }
        if (call == 2) { assert(length == 2); rc = ESP_ERR_TIMEOUT; }
        if (call == 3) { assert(length == 0); rc = ESP_ERR_NOT_FINISHED; }
        if (call == 4) { assert(length == 0); }
    }
    assert(usb_size + count <= sizeof(usb_data));
    memcpy(usb_data + usb_size, data, count); usb_size += (unsigned)count; *queued = count;
    return rc;
}

static void run_sender(void (*fn)(void *), QueueHandle_t queue) {
    /* 空队列处模拟阻塞并结束本次执行；任何失败重试都须在任务内部恢复后才能到达这里。 */
    if (setjmp(drained) == 0) fn(queue);
    assert(!api_lock.held);
}
static void recover_network(void) {
    if (delay_calls == 1) assert(receiver_udp_start(1234) == ESP_OK);
    else if (delay_calls == 2) { state.remote_port = 7654; receiver_udp_refresh_remote(); }
    else assert(!"unexpected retry");
}
int main(void) {
    uint8_t data[] = {0, 0, '\r', '\n'};
    assert(!receiver_udp_send_cdc(data, sizeof(data)));
    assert(receiver_udp_start(1234) == ESP_ERR_INVALID_STATE);
    /* 覆盖两个队列及两个发送任务的资源创建失败，不能发布半初始化句柄或遗留任务。 */
    for (unsigned mode = 0; mode < 4; ++mode) {
        queue_calls = task_calls = 0;
        fail_queue_at = mode < 2 ? mode + 1 : 0;
        fail_task_at = mode >= 2 ? mode - 1 : 0;
        assert(receiver_udp_init() == ESP_ERR_NO_MEM);
        assert(!cdc_to_udp_queue && !udp_to_cdc_queue && !live_queues && !live_tasks);
    }
    fail_queue_at = fail_task_at = queue_calls = task_calls = 0;
    assert(receiver_udp_init() == ESP_OK);
    assert(receiver_udp_init() == ESP_OK && task_calls == 2 && live_queues == 2 && live_tasks == 2);
    assert(!receiver_udp_send_cdc(NULL, 1));
    assert(!receiver_udp_send_cdc(data, 0));
    assert(!receiver_udp_send_cdc(data, RECEIVER_CDC_UDP_PACKET_SIZE + 1));
    for (unsigned i = 0; i < 10; ++i) { data[0] = (uint8_t)i; assert(receiver_udp_send_cdc(data, 4)); }
    assert(!receiver_udp_send_cdc(data, 4));
    memset(data, 0xff, sizeof(data)); /* 入队必须为数据副本，不能引用 CDC 回调的临时缓冲。 */
    fail_first_send = true; delay_hook = recover_network;
    run_sender(cdc_to_udp_task, cdc_to_udp_queue);
    delay_hook = NULL;
    assert(sent_count == 10 && send_attempts == 11 && delay_calls == 2);
    assert(send_ports[0] == 4567 && send_ports[1] == 7654);
    for (unsigned i = 0; i < 10; ++i) assert(sent[i][0] == i && sent[i][1] == 0 && sent[i][2] == '\r' && sent[i][3] == '\n');

    /* UDP 接收 12 包，仅保留前 10 包；随后 USB 先不可用、再部分入队，最后零长度 flush。 */
    rx_count = 12;
    udp_receive_context->fn(udp_receive_context); udp_receive_context->stopped = true;
    assert(udp_to_cdc_queue->count == 10 && active_socket == -1);
    assert(kcp_count - kcp_read == 2); /* 队列满后消息保留 KCP，不在应用边界丢弃。 */
    usb_partial_script = true;
    run_sender(udp_to_cdc_task, udp_to_cdc_queue);
    assert(usb_size == 40 && usb_calls == 14);
    assert(usb_lengths[0] == 4 && usb_lengths[1] == 4 && usb_lengths[2] == 2);
    assert(usb_lengths[3] == 0 && usb_lengths[4] == 0);
    for (unsigned i = 0; i < 10; ++i) assert(usb_data[i * 4] == i && usb_data[i * 4 + 1] == 0 && usb_data[i * 4 + 2] == '\r' && usb_data[i * 4 + 3] == '\n');

    /* stop 超时后 start 继续回收；队列不清空，发送任务不重复创建。 */
    QueueHandle_t saved_cdc = cdc_to_udp_queue, saved_udp = udp_to_cdc_queue;
    assert(receiver_udp_start(1234) == ESP_OK);
    const uint8_t pending[] = {42, 0, '\r', '\n'};
    assert(receiver_udp_send_cdc(pending, sizeof(pending)));
    udp_cdc_packet_t packet = {.length = sizeof(pending)};
    memcpy(packet.data, pending, sizeof(pending)); assert(xQueueSend(udp_to_cdc_queue, &packet, 0));
    join_timeout = true;
    assert(receiver_udp_stop(0) == ESP_ERR_TIMEOUT && udp_receive_context != NULL);
    assert(cdc_to_udp_queue->count == 1 && udp_to_cdc_queue->count == 1);
    assert(receiver_udp_start(4321) == ESP_OK);
    assert(saved_cdc == cdc_to_udp_queue && saved_udp == udp_to_cdc_queue && task_calls == 2);
    usb_partial_script = false;
    run_sender(cdc_to_udp_task, cdc_to_udp_queue);
    run_sender(udp_to_cdc_task, udp_to_cdc_queue);
    assert(sent_count == 11 && memcmp(sent[10], pending, 4) == 0);
    assert(usb_size == 44 && memcmp(usb_data + 40, pending, 4) == 0);
    assert(receiver_udp_stop(1000) == ESP_OK && udp_receive_context == NULL);
    vQueueDelete(cdc_to_udp_queue); vQueueDelete(udp_to_cdc_queue);
    puts("receiver UDP queue regression tests passed");
    return 0;
}
