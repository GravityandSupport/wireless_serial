#include "role_detect.h"

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_err.h"
#include "system_state.h"

static const char *TAG = "role_detect";

/* 中断只投递一个字节通知；去抖不做，电平跳变一律重启（用户要求直接重启）。 */
static QueueHandle_t restart_queue;

/* GPIO 中断回调：ISR 上下文只能投递事件，重启由任务执行。 */
static void IRAM_ATTR role_change_isr(void *arg)
{
    (void)arg;
    const uint8_t notify = 1;
    BaseType_t higher_priority_woken = pdFALSE;
    xQueueSendFromISR(restart_queue, &notify, &higher_priority_woken);
    if (higher_priority_woken) {
        portYIELD_FROM_ISR();
    }
}

/* 等待中断事件并重启；阻塞在队列上，无其他逻辑。 */
static void restart_task(void *param)
{
    (void)param;
    uint8_t notify = 0;
    while (xQueueReceive(restart_queue, &notify, portMAX_DELAY) == pdTRUE) {
        ESP_LOGW(TAG, "Role GPIO level changed; restarting to re-detect role");
        esp_restart();
    }
    vTaskDelete(NULL);
}

esp_err_t role_detect_init(void)
{
    /* 输入 + 内部上拉：悬空引脚稳定读高电平，避免未接线时角色随机。 */
    const gpio_config_t input_conf = {
        .pin_bit_mask = 1ULL << ROLE_DETECT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE, /* 任意电平跳变都要求重启重选角色。 */
    };
    const esp_err_t conf_err = gpio_config(&input_conf);
    if (conf_err != ESP_OK) {
        return conf_err;
    }

    /* 读取电平并按映射宏写入角色；本函数在任何消费者启动前串行执行，
     * 写入一次后运行期间不变，直接赋值即可，后续读取走 system_state_role() 免锁。 */
    const int level = gpio_get_level(ROLE_DETECT_GPIO);
    const uint8_t role = (level == ROLE_DETECT_TX_LEVEL) ? DEVICE_ROLE_TRANSMITTER
                                                         : DEVICE_ROLE_RECEIVER;
    system_state_get()->device_role = role;
    ESP_LOGI(TAG, "Role GPIO=%d level=%d role=%s", (int)ROLE_DETECT_GPIO, level,
             role == DEVICE_ROLE_TRANSMITTER ? "transmitter" : "receiver");

    /* 事件队列深度 1 足够：重启前的重复跳变只会再次投递同一个"重启"请求。 */
    if (restart_queue == NULL) {
        restart_queue = xQueueCreate(1, sizeof(uint8_t));
        if (restart_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
        if (xTaskCreate(restart_task, "role_restart", 2048, NULL,
                        tskIDLE_PRIORITY + 2, NULL) != pdTRUE) {
            vQueueDelete(restart_queue);
            restart_queue = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    const esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        /* INVALID_STATE 表示其他模块已安装服务，直接复用即可。 */
        return isr_err;
    }
    return gpio_isr_handler_add(ROLE_DETECT_GPIO, role_change_isr, NULL);
}
