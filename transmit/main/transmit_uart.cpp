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
#include "../../receive/main/ThreadSafeBoundedQueue.h"
#include "../../receive/main/safe_thread.h"
#include "sdkconfig.h"
#include "data_relay.h"
#include "system_state.h"
#include "soc/uart_reg.h"
#include "soc/gpio_reg.h"
#include "soc/gpio_sig_map.h"
#include "../../common/ble_config.h"

#define DATA_UART UART_NUM_1
static const char *TAG = "transmit_uart";
static int uart_fd = -1;

static uart_config_t active_config;

static SafeThread receive_thread;

static esp_err_t uart_apply_settings(const uart_config_t *config)
{
    // 运行期使用字段 setter，不调用会复位 RX/TX FIFO 的 uart_param_config。
    esp_err_t err = uart_set_word_length(DATA_UART, config->data_bits);
    if (err == ESP_OK) err = uart_set_stop_bits(DATA_UART, config->stop_bits);
    if (err == ESP_OK) err = uart_set_parity(DATA_UART, config->parity);
    if (err == ESP_OK) err = uart_set_baudrate(DATA_UART, config->baud_rate);
    return err;
}

static esp_err_t uart_apply_requested_config(const uart_config_t *config)
{
    // 等待旧参数下已提交的最后一字节离开 FIFO，最长 1 秒；超时保留旧配置并记录失败。
    esp_err_t err = uart_wait_tx_done(DATA_UART, pdMS_TO_TICKS(1000));
    if (err == ESP_OK) {
        err = uart_apply_settings(config);
        if (err == ESP_OK) {
            active_config = *config;
            // 只在硬件整组参数成功应用后发布，失败及回滚不改变全局参数。
            system_state_lock();
            system_state_t *state = system_state_get();
            state->baud_rate = config->baud_rate;
            state->data_bits = (uint8_t)config->data_bits + 5;
            state->stop_bits = config->stop_bits == UART_STOP_BITS_1 ? BLE_CONFIG_STOP_BITS_1 :
                               config->stop_bits == UART_STOP_BITS_1_5 ? BLE_CONFIG_STOP_BITS_1_5 :
                               BLE_CONFIG_STOP_BITS_2;
            state->parity = config->parity == UART_PARITY_ODD ? BLE_CONFIG_PARITY_ODD :
                            config->parity == UART_PARITY_EVEN ? BLE_CONFIG_PARITY_EVEN :
                            BLE_CONFIG_PARITY_NONE;
            system_state_unlock();
        } else {
            // 避免 setter 中途失败后长期留下半套配置；回滚仍失败时必须显式记录。
            const esp_err_t rollback = uart_apply_settings(&active_config);
            if (rollback != ESP_OK) ESP_LOGE(TAG, "UART configuration rollback failed: %s", esp_err_to_name(rollback));
        }
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "UART config applied; baud=%d data_bits=%u stop_idf=%u parity_idf=%u",
                 config->baud_rate, (unsigned)config->data_bits + 5,
                 (unsigned)config->stop_bits, (unsigned)config->parity);
    } else {
        ESP_LOGW(TAG, "UART configuration apply failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t transmit_uart_request_config(uint32_t baud_rate, uint8_t data_bits,
                                      uint8_t stop_bits, uint8_t parity)
{
    if (baud_rate == 0 || baud_rate > UART_BITRATE_MAX || data_bits < 5 || data_bits > 8 ||
        stop_bits > BLE_CONFIG_STOP_BITS_2 || parity > BLE_CONFIG_PARITY_SPACE) {
        return ESP_ERR_INVALID_ARG;
    }
    // ESP-IDF UART 驱动仅提供 None/Odd/Even；不能将 CDC Mark/Space 静默替换为其他校验。
    if (parity == BLE_CONFIG_PARITY_MARK || parity == BLE_CONFIG_PARITY_SPACE) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (uart_fd < 0) return ESP_ERR_INVALID_STATE;

    uint32_t source_hz = 0;
    esp_err_t err = uart_get_sclk_freq(UART_SCLK_DEFAULT, &source_hz);
    if (err != ESP_OK) return err;
    // IDF setter 不检查分频器溢出；低波特率也须校验，防止截断后得到错误速率。
    if ((uint64_t)source_hz > (uint64_t)baud_rate * UART_CLKDIV_V) return ESP_ERR_INVALID_ARG;

    uart_config_t config = {0};
    config.baud_rate = (int)baud_rate;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;
    switch (data_bits) {
    case 5: config.data_bits = UART_DATA_5_BITS; break;
    case 6: config.data_bits = UART_DATA_6_BITS; break;
    case 7: config.data_bits = UART_DATA_7_BITS; break;
    default: config.data_bits = UART_DATA_8_BITS; break;
    }
    switch (stop_bits) {
    case BLE_CONFIG_STOP_BITS_1: config.stop_bits = UART_STOP_BITS_1; break;
    case BLE_CONFIG_STOP_BITS_1_5: config.stop_bits = UART_STOP_BITS_1_5; break;
    default: config.stop_bits = UART_STOP_BITS_2; break;
    }
    switch (parity) {
    case BLE_CONFIG_PARITY_ODD: config.parity = UART_PARITY_ODD; break;
    case BLE_CONFIG_PARITY_EVEN: config.parity = UART_PARITY_EVEN; break;
    default: config.parity = UART_PARITY_DISABLE; break;
    }
    
    return uart_apply_requested_config(&config);
}

static void uart_receive_task(void)
{
    uint8_t data[TRANSMIT_UART_UDP_SIZE];
    while (receive_thread.isRunning()) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(uart_fd, &reads);
        /* 每轮重建集合；等待由 UART 驱动中断唤醒，不轮询字节。 */
        // 有限等待允许停止线程；只有可读后才进入 RX 锁，不阻塞参数切换。
        struct timeval timeout = {0, 20000};
        int ready = select(uart_fd + 1, &reads, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno != EINTR) {
                ESP_LOGW(TAG, "UART select failed: %d", errno);
                SafeThread::msDelay(20);
            }
            continue;
        }
        if (FD_ISSET(uart_fd, &reads)) {
            // 仅保护本次非阻塞读取；不在 select 或 UDP 入队期间持锁。
            ssize_t length = read(uart_fd, data, sizeof(data));
            if (length > 0 && !data_relay_uart_push(data, (size_t)length)) {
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

    err = uart_set_loop_back(DATA_UART, false);    // 关闭硬件内部回环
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
    
    active_config = config;
    receive_thread.set_callback(uart_receive_task);
    receive_thread.start("uart_select");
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
    if (written != NULL) *written = 0;
    if ((data == NULL && length != 0) || length > INT_MAX) return ESP_ERR_INVALID_ARG;
    if (uart_fd < 0) return ESP_ERR_INVALID_STATE;

    size_t offset = 0;
    while (offset < length) {
        const int count = uart_write_bytes(DATA_UART, data + offset, length - offset);
        // 返回实际已发送前缀；失败交给中继线程续传，避免重复发送或负数转无符号。
        if (count <= 0) break;
        offset += (size_t)count;
    }
    if (written != NULL) *written = offset;
    return offset == length ? ESP_OK : ESP_FAIL;
}
