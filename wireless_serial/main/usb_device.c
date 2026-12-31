/* 两端共用的 USB 设备模块：TinyUSB 驱动安装及 CDC/HID 回调集中在此，
 * 原位于 receiver/receiver_usb.c，因两个角色开机都要初始化 USB 而上移顶层。
 * 回调本身不感知设备角色，数据及线路事件的业务去向按
 * system_state_t.device_role 分发；本模块在初始化阶段按角色选择
 * 字符串描述符及 CDC 线路事件回调。 */

#include "usb_device.h"
#include <string.h>
#include "esp_log.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "ota.h"
#include "receiver_def.h" // RECEIVER_EVENT_SEND_UART_CONFIG 及 CDC 编码宏
#include "system_state.h"

/* 两端中继接口同名头文件，必须带子目录前缀显式包含。 */
#include "receiver/data_relay.h"
#include "transmitter/data_relay.h"

static const char *TAG = "usb_device";

/* DTR 上升时向主机发送的欢迎图案；属接收端 CDC→网络链路的业务数据，发送端不会使用。 */
static const char hello_logo[] = {
    "\n\n"
    "              #########         #########   ##############################   #########                        #########                        #####################  \n"
    "             #########         #########   ##############################   #########                        #########                        #####################  \n"
    "            #########         #########   ##############################   #########                        #########                        #####################  \n"
    "           #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "          #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "         #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "        ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "       ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "      ###########################   ##############################   #########                        #########                        #########   #########  \n"
    "     #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "    #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "   #########         #########   #########                        #########                        #########                        #########   #########  \n"
    "  #########         #########   ##############################   ##############################   ##############################   #####################  \n"
    " #########         #########   ##############################   ##############################   ##############################   #####################  \n"
    "#########         #########   ##############################   ##############################   ##############################   #####################  \n"
};

static bool role_is_transmitter(void)
{
    /* 角色运行期间不变，免锁读取，避免 TinyUSB 回调高频路径的互斥量开销。 */
    return system_state_role() == DEVICE_ROLE_TRANSMITTER;
}

bool usb_device_send_hid(uint16_t function_code, uint8_t sub_function_code,
                         uint8_t *data, uint8_t data_length)
{
    if (data_length > RECEIVER_HID_MAX_DATA_SIZE || (data_length != 0 && data == NULL)) {
        return false;
    }

    uint8_t report[RECEIVER_HID_REPORT_SIZE] = {
        0xAA, 0x55, (uint8_t)(function_code >> 8), (uint8_t)function_code,
        sub_function_code, data_length,
    };
    if (data_length != 0) {
        memcpy(report + RECEIVER_HID_HEADER_SIZE, data, data_length);
    }

    bool sent;
    if (!tud_hid_ready()) {
        sent = false;
    } else {
        sent = tud_hid_report(0, report, sizeof(report));
    }
    return sent;
}

/* Vendor page 0xFF00, usage 1; 64-byte input/output, no Report ID.
 * Host HID APIs may require a leading zero ID byte before the payload.
 */
static const uint8_t report_descriptor[] = {
    0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, RECEIVER_HID_REPORT_SIZE,
    0x09, 0x01, 0x81, 0x02,
    0x09, 0x02, 0x91, 0x02, 0xC0,
};

/* 语言 ID 描述符两端一致；产品名与序列号按开机角色选择，
 * 让 PC 在设备管理器里能直接区分接收端/发送端，避免插两台设备时混淆。
 * 表布局与配置描述符中的字符串索引对齐：
 * [0] 语言 ID、[1] 厂商、[2] 产品名、[3] 序列号、[4] CDC 接口名、[5] HID 接口名。 */
static const char langid_string[] = {0x09, 0x04};
static const char *const strings_receiver[] = {
    langid_string, "Espressif", "Wireless Serial Receiver", "receiver-test", "CDC-ACM", "Custom HID",
};
static const char *const strings_transmitter[] = {
    langid_string, "Espressif", "Wireless Serial Transmitter", "transmitter-test", "CDC-ACM", "Custom HID",
};

static const uint8_t configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0,
                         TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_HID_INOUT_DESC_LEN,
                         0, 100),
    TUD_CDC_DESCRIPTOR(0, 4, 0x81, 8, 0x02, 0x82, 64),
    TUD_HID_INOUT_DESCRIPTOR(2, 5, HID_ITF_PROTOCOL_NONE,
                            sizeof(report_descriptor), 0x03, 0x83, RECEIVER_HID_REPORT_SIZE, 10),
};

const uint8_t *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return report_descriptor;
}

//  当 USB 主机发送 GET_REPORT 控制请求，要求设备返回某个特定的 HID 报告时，此回调被触发。
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                              hid_report_type_t report_type, uint8_t *buffer,
                              uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0; /* Verification only: no input report available. */
}

// 当 USB 主机向设备发送 SET_REPORT 控制请求，或者通过中断 OUT 端点发来数据时，TinyUSB 会调用此回调。
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, const uint8_t *buffer,
                           uint16_t bufsize)
{
    /* Handles interrupt OUT and control SET_REPORT output transfers. */
    if (instance != 0 || report_id != 0 ||
        (report_type != HID_REPORT_TYPE_OUTPUT && report_type != HID_REPORT_TYPE_INVALID)) {
        return;
    }
    if (buffer == NULL || bufsize == 0 || bufsize > RECEIVER_HID_REPORT_SIZE) {
        ESP_LOGW(TAG, "Invalid HID report size: %u", (unsigned)bufsize);
        return;
    }

    /* 报告去向因角色而异：复制进当前角色的中继 HID 队列（两端各自维护队列与消费线程）。 */
    if (role_is_transmitter()) {
        transmit_relay_hid_push(buffer, bufsize);
    } else {
        receiver_relay_hid_push(buffer, bufsize);
    }
}

bool usb_device_ota_pack_status_report(uint8_t status)
{
    return usb_device_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_STATUS,
                               &status, sizeof(status));
}

static void cdc_rx(int itf, cdcacm_event_t *event)
{
    (void)event;
    uint8_t buffer[64];
    size_t size;
    /* 回调只复制并唤醒任务，不能在 TinyUSB 任务里擦除/写入 Flash 或等待流控。 */
    while (tinyusb_cdcacm_read(itf, buffer, sizeof(buffer), &size) == ESP_OK && size > 0) {
        if (ota_is_active()) {
            if (!ota_push(buffer, size)) {
                ESP_LOGW(TAG, "OTA CDC 接收不可用");
            }
        } else if (!role_is_transmitter()) {
            /* 非 OTA 数据仅接收端转交中继发送队列；发送端 CDC 只用于 OTA 通道，直接丢弃。 */
            receiver_relay_cdc_push(buffer, size);
        }
    }
}

static void on_line_state_changed(int itf, cdcacm_event_t *event)
{
    (void)itf;
    if (event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }
    const bool dtr = event->line_state_changed_data.dtr;
    const bool rts = event->line_state_changed_data.rts;
    system_state_lock();
    system_state_t *state = system_state_get();
    const bool line_state_changed = state->dtr_state != dtr || state->rts_state != rts;
    state->dtr_state = dtr;
    state->rts_state = rts;
    system_state_unlock();

    if (!line_state_changed) {
        return;
    }
    ESP_LOGI(TAG, "CDC line state changed: DTR=%d RTS=%d", dtr, rts);
    if (dtr && !role_is_transmitter()) {
        /* 仅接收端回发欢迎图案；不包含结尾 NUL，入队不等待 USB 发送完成。 */
        if (!receiver_relay_udp_push((const uint8_t *)hello_logo, sizeof(hello_logo) - 1)) {
            ESP_LOGW(TAG, "CDC logo enqueue failed");
        }
    }
}

static void on_line_coding_changed(int itf, cdcacm_event_t *event)
{
    (void)itf;
    if (event == NULL || event->type != CDC_EVENT_LINE_CODING_CHANGED) {
        return;
    }
    const cdc_line_coding_t *coding = event->line_coding_changed_data.p_line_coding;
    if (coding == NULL) {
        return;
    }
    // 发送端 UART 参数以接收端 BLE 下发为准；PC 侧 CDC 编码仅接收端消费。
    if (role_is_transmitter()) {
        return;
    }

    // 校验沿用 CDC 编码，回调中仅保存同一份完整快照；无效参数不覆盖上一次配置。
    if (coding->bit_rate == 0 || coding->data_bits < 5 || coding->data_bits > 8 ||
        coding->stop_bits > BLE_CONFIG_STOP_BITS_2 || coding->parity > BLE_CONFIG_PARITY_SPACE) {
        ESP_LOGW(TAG, "Unsupported CDC line coding; bit_rate=%lu data_bits=%u",
                 (unsigned long)coding->bit_rate, (unsigned)coding->data_bits);
        return;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    const bool changed = state->baud_rate != coding->bit_rate ||
                         state->data_bits != coding->data_bits ||
                         state->stop_bits != coding->stop_bits || state->parity != coding->parity;
    state->baud_rate = coding->bit_rate;
    state->data_bits = coding->data_bits;
    state->stop_bits = coding->stop_bits;
    state->parity = coding->parity;
    system_state_unlock();
    // 同步 BLE 写入可能等待回调，交给事件线程下发串口配置，避免阻塞 USB 服务。
    if (changed && !receiver_relay_event_push(RECEIVER_EVENT_SEND_UART_CONFIG)) {
        ESP_LOGW(TAG, "CDC UART configuration event queue full");
    }
}

esp_err_t usb_device_init(void)
{
    /* 角色由开机 GPIO 电平写入且运行期间不变，免锁读取即可；
     * 必须在 role_detect_init 之后调用，否则读到的是未初始化的默认角色。 */
    const bool transmitter = system_state_role() == DEVICE_ROLE_TRANSMITTER;

    /* HID 消费线程已由当前角色的中继初始化启动，USB 回调只复制入角色队列。 */
    const char *const *strings = transmitter ? strings_transmitter : strings_receiver;
    const tinyusb_config_t config = {
        .device_descriptor = NULL,
        .string_descriptor = strings,
        .string_descriptor_count = transmitter
            ? sizeof(strings_transmitter) / sizeof(strings_transmitter[0])
            : sizeof(strings_receiver) / sizeof(strings_receiver[0]),
        .external_phy = false,
        .configuration_descriptor = configuration_descriptor,
    };
    esp_err_t ret = tinyusb_driver_install(&config);
    if (ret != ESP_OK) {
        return ret;
    }
    const tinyusb_config_cdcacm_t cdc = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = cdc_rx,
        /* 接口组合两端一致（CDC 承载 OTA 固件字节/接收端业务数据，HID 承载控制命令），
         * 仅线路事件按角色区分：发送端 UART 参数来自接收端 BLE 下发，DTR/RTS
         * 无业务用途，不注册回调，避免无意义的系统状态写入与日志。 */
        .callback_line_state_changed = transmitter ? NULL : on_line_state_changed,
        .callback_line_coding_changed = transmitter ? NULL : on_line_coding_changed,
    };
    ret = tusb_cdc_acm_init(&cdc);
    if (ret != ESP_OK) {
        tinyusb_driver_uninstall();
        return ret;
    }
    ESP_LOGI(TAG, "USB CDC-ACM + custom HID initialized (%s)",
             transmitter ? "transmitter" : "receiver");
    return ESP_OK;
}
