/* 参照 ESP-IDF v5.2.1 官方 CC0 示例 examples/system/select/main/select_example.c。
 * 项目适配：实际引脚、原始二进制透传、错误清理及 UDP 入队；不开启示例回环。 */
#include "transmit_uart.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/lock.h>
#include <sys/select.h>
#include <unistd.h>
#include "driver/uart.h"
#include "esp_vfs_dev.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "udp_sender.h"

#define DATA_UART UART_NUM_1
static const char *TAG = "transmit_uart";
static int uart_fd = -1;
static _lock_t tx_lock;

static void uart_receive_task(void *arg)
{
    uint8_t data[TRANSMIT_UART_UDP_SIZE];
    for (;;) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(uart_fd, &reads);
        /* 每轮重建集合；等待由 UART 驱动中断唤醒，不轮询字节。 */
        int ready = select(uart_fd + 1, &reads, NULL, NULL, NULL);
        if (ready < 0) {
            if (errno != EINTR) {
                ESP_LOGW(TAG, "UART select failed: %d", errno);
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            continue;
        }
        if (FD_ISSET(uart_fd, &reads)) {
            ssize_t length = read(uart_fd, data, sizeof(data));
            if (length > 0 && !udp_sender_enqueue_uart(data, (size_t)length)) {
                ESP_LOGW(TAG, "UART-to-UDP queue full; dropping new data");
            } else if (length < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                ESP_LOGW(TAG, "UART read failed: %d", errno);
            }
        }
    }
}

esp_err_t transmit_uart_init(void)
{
    /* 初始化只在 app_main 调用，运行期不卸载，接收任务始终持有有效 fd。 */
    if (uart_fd >= 0) return ESP_OK;
    const uart_config_t config = {
        .baud_rate = CONFIG_TRANSMIT_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(DATA_UART, &config);
    if (err != ESP_OK) return err;
    err = uart_set_pin(DATA_UART, CONFIG_TRANSMIT_UART_TX_GPIO, CONFIG_TRANSMIT_UART_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;
    /* TX 缓冲为 0：直接等待硬件 FIFO；应用队列独立保存待发 UDP。 */
    err = uart_driver_install(DATA_UART, 2048, 0, 0, NULL, 0);
    if (err != ESP_OK) return err;
    uart_fd = open("/dev/uart/1", O_RDWR | O_NONBLOCK);
    if (uart_fd < 0 || uart_fd >= FD_SETSIZE) { err = ESP_FAIL; goto fail; }
    esp_vfs_dev_uart_use_driver(DATA_UART);
    /* VFS 默认会转换换行，二进制透传必须对 UART1 单独关闭转换。 */
    esp_vfs_dev_uart_port_set_rx_line_endings(DATA_UART, ESP_LINE_ENDINGS_LF);
    esp_vfs_dev_uart_port_set_tx_line_endings(DATA_UART, ESP_LINE_ENDINGS_LF);
    if (xTaskCreate(uart_receive_task, "uart_select", 3072, NULL, 5, NULL) != pdPASS) {
        err = ESP_ERR_NO_MEM; goto fail;
    }
    ESP_LOGI(TAG, "UART1 TX=%d RX=%d baud=%d 8N1", CONFIG_TRANSMIT_UART_TX_GPIO,
             CONFIG_TRANSMIT_UART_RX_GPIO, CONFIG_TRANSMIT_UART_BAUD_RATE);
    return ESP_OK;
fail:
    if (uart_fd >= 0) close(uart_fd);
    uart_fd = -1;
    uart_driver_delete(DATA_UART);
    return err;
}

esp_err_t transmit_uart_send(const uint8_t *data, size_t length, size_t *written)
{
    if (written) *written = 0;
    if ((data == NULL && length != 0) || length > INT_MAX) return ESP_ERR_INVALID_ARG;
    if (uart_fd < 0) return ESP_ERR_INVALID_STATE;
    _lock_acquire(&tx_lock);
    size_t offset = 0;
    while (offset < length) {
        int count = uart_write_bytes(DATA_UART, data + offset, length - offset);
        if (count <= 0) break;
        offset += (size_t)count;
    }
    _lock_release(&tx_lock);
    if (written) *written = offset;
    return offset == length ? ESP_OK : ESP_FAIL;
}
