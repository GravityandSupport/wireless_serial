#include "receiver_udp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/lock.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "system_state.h"

static const char *TAG = "receiver_udp";
#define UDP_RECEIVE_TASK_STACK_SIZE 8192

static _lock_t api_lock;
static int active_socket = -1;
static uint16_t active_port;
/* 本模块只创建一个接收任务，大缓冲区放在静态 RAM，避免占用任务栈。 */
static char receive_buffer[RECEIVER_UDP_BUFFER_SIZE];

static void udp_receive_task(void *arg)
{
    int sock = (int)(intptr_t)arg;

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
        char peer_ip[INET_ADDRSTRLEN];
        const char *ip = inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        ESP_LOGI(TAG, "Received %d bytes from %s:%u: %.*s", (int)length,
                 ip != NULL ? ip : "unknown", (unsigned)ntohs(peer.sin_port),
                 (int)length, receive_buffer);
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
    if (xTaskCreate(udp_receive_task, "receiver_udp", UDP_RECEIVE_TASK_STACK_SIZE, (void *)(intptr_t)sock,
                    5, NULL) != pdPASS) {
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
