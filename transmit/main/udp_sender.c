#include "udp_sender.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/lock.h>
#include <sys/select.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_random.h"
#include "wifi_station.h"
#include "transmit_uart.h"

typedef struct { size_t length; uint8_t data[TRANSMIT_UART_UDP_SIZE]; } uart_packet_t;
typedef struct { size_t length; uint8_t data[TRANSMIT_UDP_UART_SIZE]; } udp_packet_t;
static const char *TAG = "udp_sender";
/* 两个方向使用独立 FreeRTOS 队列，内置同步保护；接收任务不等待发送完成。 */
static QueueHandle_t uart_to_udp;
static QueueHandle_t udp_to_uart;
static _lock_t endpoint_lock;
static struct sockaddr_in target;
static uint16_t local_port;
static bool initialized;

static bool wifi_ready(void)
{
    receiver_wifi_status_t status;
    return receiver_wifi_get_status(&status) == ESP_OK && status.has_ip;
}

uint16_t udp_sender_local_port(void)
{
    _lock_acquire(&endpoint_lock);
    uint16_t port = local_port;
    _lock_release(&endpoint_lock);
    return port;
}

bool udp_sender_enqueue_uart(const uint8_t *data, size_t length)
{
    if (!uart_to_udp || !data || length == 0 || length > TRANSMIT_UART_UDP_SIZE) return false;
    uart_packet_t packet = {.length = length};
    memcpy(packet.data, data, length);
    return xQueueSend(uart_to_udp, &packet, 0) == pdTRUE;
}

static void uart_to_udp_task(void *arg)
{
    uart_packet_t packet;
    int sock = -1;
    for (;;) {
        xQueueReceive(uart_to_udp, &packet, portMAX_DELAY);
        /* 队头保留在任务本地，发送成功才取下一项；断网或未配置时保持顺序。
         * 独立任务重试，不影响 UDP→UART 方向。 */
        for (;;) {
            _lock_acquire(&endpoint_lock);
            struct sockaddr_in destination = target;
            _lock_release(&endpoint_lock);
            if (wifi_ready() && destination.sin_port && destination.sin_addr.s_addr) {
                if (sock < 0) {
                    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (sock >= 0 && fcntl(sock, F_SETFL, O_NONBLOCK) < 0) {
                        close(sock); sock = -1;
                    }
                }
                if (sock >= 0) {
                    ssize_t sent = sendto(sock, packet.data, packet.length, 0,
                                          (struct sockaddr *)&destination, sizeof(destination));
                    if (sent == (ssize_t)packet.length) break;
                    /* UDP 是原子报文，不拆分短发送；失败保留整包，并避免忙等。 */
                    if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOMEM) {
                        close(sock); sock = -1;
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

static void udp_to_uart_task(void *arg)
{
    udp_packet_t packet;
    for (;;) {
        xQueueReceive(udp_to_uart, &packet, portMAX_DELAY);
        size_t offset = 0;
        while (offset < packet.length) {
            size_t written = 0;
            esp_err_t err = transmit_uart_send(packet.data + offset, packet.length - offset, &written);
            /* 部分发送后只续发后缀，避免串口重复数据。 */
            offset += written;
            if (err != ESP_OK) vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

static void udp_receive_task(void *arg)
{
    udp_packet_t packet;
    uint16_t selected_port = 0;
    for (;;) {
        while (!wifi_ready()) vTaskDelay(pdMS_TO_TICKS(100));
        int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        struct sockaddr_in local = {
            .sin_family = AF_INET,
            .sin_addr.s_addr = htonl(INADDR_ANY),
        };
        bool bound = false;
        /* 重建优先复用端口；冲突时在 1000..9999 内重选，绑定成功才对外公布。 */
        for (unsigned attempt = 0; attempt < 32; ++attempt) {
            if (!selected_port) selected_port = (uint16_t)(1000 + esp_random() % 9000);
            local.sin_port = htons(selected_port);
            if (bind(sock, (struct sockaddr *)&local, sizeof(local)) == 0) { bound = true; break; }
            if (errno != EADDRINUSE) break;
            selected_port = 0;
        }
        if (!bound || sock >= FD_SETSIZE || fcntl(sock, F_SETFL, O_NONBLOCK) < 0) {
            close(sock); vTaskDelay(pdMS_TO_TICKS(100)); continue;
        }
        _lock_acquire(&endpoint_lock);
        local_port = selected_port;
        _lock_release(&endpoint_lock);
        ESP_LOGI(TAG, "UDP listening on %u", (unsigned)selected_port);
        for (;;) {
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(sock, &reads);
            struct timeval timeout = {.tv_sec = 1};
            int ready = select(sock + 1, &reads, NULL, NULL, &timeout);
            if (ready < 0) {
                if (errno == EINTR) continue;
                ESP_LOGW(TAG, "UDP select failed: %d", errno); break;
            }
            if (ready > 0 && FD_ISSET(sock, &reads)) {
                /* 多留一字节识别超长报文；拒绝整包，禁止把截断数据当完整报文。 */
                uint8_t data[TRANSMIT_UDP_UART_SIZE + 1];
                ssize_t length = recvfrom(sock, data, sizeof(data), 0, NULL, NULL);
                if (length > 0 && length <= TRANSMIT_UDP_UART_SIZE) {
                    memcpy(packet.data, data, (size_t)length);
                    packet.length = (size_t)length;
                    if (xQueueSend(udp_to_uart, &packet, 0) != pdTRUE)
                        ESP_LOGW(TAG, "UDP-to-UART queue full; dropping new packet");
                } else if (length > TRANSMIT_UDP_UART_SIZE) {
                    ESP_LOGW(TAG, "Oversized UDP packet dropped");
                } else if (length < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    break;
                }
            }
        }
        _lock_acquire(&endpoint_lock);
        local_port = 0;
        _lock_release(&endpoint_lock);
        close(sock);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t udp_sender_init(void)
{
    if (initialized) return ESP_OK;
    uart_to_udp = xQueueCreate(TRANSMIT_FORWARD_QUEUE_COUNT, sizeof(uart_packet_t));
    udp_to_uart = xQueueCreate(TRANSMIT_FORWARD_QUEUE_COUNT, sizeof(udp_packet_t));
    if (!uart_to_udp || !udp_to_uart) goto fail;
    TaskHandle_t send_task = NULL, uart_task = NULL;
    if (xTaskCreate(uart_to_udp_task, "uart_udp_send", 4096, NULL, 5, &send_task) != pdPASS) goto fail;
    if (xTaskCreate(udp_to_uart_task, "udp_uart_send", 4096, NULL, 5, &uart_task) != pdPASS) {
        vTaskDelete(send_task); goto fail;
    }
    if (xTaskCreate(udp_receive_task, "udp_select", 5120, NULL, 5, NULL) != pdPASS) {
        /* 启动阶段尚无生产者，工作任务只会等在空队列，删除无持锁风险。 */
        vTaskDelete(send_task); vTaskDelete(uart_task); goto fail;
    }
    initialized = true;
    return ESP_OK;
fail:
    if (uart_to_udp) vQueueDelete(uart_to_udp);
    if (udp_to_uart) vQueueDelete(udp_to_uart);
    uart_to_udp = NULL; udp_to_uart = NULL;
    return ESP_ERR_NO_MEM;
}

esp_err_t udp_sender_start(const char *target_ip, uint16_t port)
{
    struct sockaddr_in destination = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (!target_ip || !port || inet_pton(AF_INET, target_ip, &destination.sin_addr) != 1 ||
        destination.sin_addr.s_addr == htonl(INADDR_ANY)) return ESP_ERR_INVALID_ARG;
    _lock_acquire(&endpoint_lock);
    target = destination;
    _lock_release(&endpoint_lock);
    return ESP_OK;
}
