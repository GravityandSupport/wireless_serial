#include "udp_sender.h"
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/lock.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "wifi_station.h"

#define UDP_SEND_INTERVAL_MS 10

static const char *TAG = "udp_sender";
static _lock_t sender_lock;
static struct sockaddr_in target;
static bool task_started;

static void udp_send_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed; errno=%d", errno);
        _lock_acquire(&sender_lock);
        task_started = false;
        _lock_release(&sender_lock);
        vTaskDelete(NULL);
        return;
    }
    uint32_t sequence = 0;
    bool waiting_for_wifi = false;

    for (;;) {
        receiver_wifi_status_t wifi_status;
        if (receiver_wifi_get_status(&wifi_status) != ESP_OK || !wifi_status.has_ip) {
            if (!waiting_for_wifi) {
                ESP_LOGI(TAG, "Waiting for Wi-Fi IPv4 before sending UDP");
                waiting_for_wifi = true;
            }
            vTaskDelay(pdMS_TO_TICKS(UDP_SEND_INTERVAL_MS));
            continue;
        }
        waiting_for_wifi = false;

        _lock_acquire(&sender_lock);
        struct sockaddr_in destination = target;
        _lock_release(&sender_lock);
        char target_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &destination.sin_addr, target_ip, sizeof(target_ip));
        char message[128];
        int length = snprintf(message, sizeof(message), "Hello from C UDP sender #%" PRIu32"\n",
                              ++sequence);
        ssize_t sent = sendto(sock, message, (size_t)length, 0,
                              (struct sockaddr *)&destination, sizeof(destination));
        if (sent < 0) {
            ESP_LOGW(TAG, "sendto %s:%u failed; errno=%d", target_ip,
                     (unsigned)ntohs(destination.sin_port), errno);
            vTaskDelay(pdMS_TO_TICKS(UDP_SEND_INTERVAL_MS));
            continue;
        }
        ESP_LOGI(TAG, "Sent to %s:%u: %s", target_ip,
                 (unsigned)ntohs(destination.sin_port), message);

        vTaskDelay(pdMS_TO_TICKS(UDP_SEND_INTERVAL_MS));
    }
}

esp_err_t udp_sender_start(const char *target_ip, uint16_t port)
{
    struct sockaddr_in destination = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
    };
    if (target_ip == NULL || port == 0 ||
        inet_pton(AF_INET, target_ip, &destination.sin_addr) != 1 ||
        destination.sin_addr.s_addr == htonl(INADDR_ANY)) {
        return ESP_ERR_INVALID_ARG;
    }
    _lock_acquire(&sender_lock);
    target = destination;
    if (!task_started) {
        if (xTaskCreate(udp_send_task, "udp_sender", 4096, NULL, 5, NULL) != pdPASS) {
            _lock_release(&sender_lock);
            return ESP_ERR_NO_MEM;
        }
        task_started = true;
    }
    _lock_release(&sender_lock);
    ESP_LOGI(TAG, "UDP test target set to %s:%u", target_ip, (unsigned)port);
    return ESP_OK;
}
