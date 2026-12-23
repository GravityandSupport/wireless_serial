#include "receiver_usb.h"
#include <string.h>
#include "esp_log.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"
#include "receiver_def.h"
#include "system_state.h"
#include "data_relay.h"
#include "ota.h"

static const char *TAG = "receiver_usb";
bool receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code,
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

static const char *strings[] = {
    (const char[]){0x09, 0x04}, "Espressif", "Wireless Serial Receiver",
    "receiver-test", "CDC-ACM", "Custom HID",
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

    data_relay_hid_push(buffer, bufsize);
}

bool receiver_usb_ota_pack_status_report(uint8_t status)
{
    return receiver_usb_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_STATUS,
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
        } else {
            data_relay_cdc_push(buffer, size);
        }
    }
}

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

static void on_line_state_changed(int itf, cdcacm_event_t *event)
{
    if (event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }
    bool dtr = event->line_state_changed_data.dtr;
    bool rts = event->line_state_changed_data.rts;
    system_state_lock();
    system_state_t *state = system_state_get();
    bool line_state_changed = state->dtr_state != dtr || state->rts_state != rts;
    state->dtr_state = dtr;
    state->rts_state = rts;
    system_state_unlock();
    /* 状态变化后直接处理；图案仅复制入队，由 CDC 发送线程异步发送。 */
    if (line_state_changed) {
        ESP_LOGI(TAG, "CDC line state changed: DTR=%d RTS=%d", dtr, rts);
        if (dtr) {
            /* 不包含结尾 NUL，回调不等待 USB 发送完成。 */
            if (!data_relay_udp_push((const uint8_t *)hello_logo, sizeof(hello_logo) - 1)) {
                ESP_LOGW(TAG, "CDC logo enqueue failed");
            }
        }
    }
}

static void on_line_coding_changed(int itf, cdcacm_event_t *event)
{
    if (event == NULL || event->type != CDC_EVENT_LINE_CODING_CHANGED ||
        event->line_coding_changed_data.p_line_coding == NULL) {
        return;
    }
    cdc_line_coding_t const *line_coding = event->line_coding_changed_data.p_line_coding;
    // 协议沿用 CDC 编码，回调中仅保存同一份完整快照；无效参数不覆盖上一次配置。
    if (line_coding->bit_rate == 0 || line_coding->data_bits < 5 || line_coding->data_bits > 8 ||
        line_coding->stop_bits > BLE_CONFIG_STOP_BITS_2 || line_coding->parity > BLE_CONFIG_PARITY_SPACE) {
        ESP_LOGW(TAG, "Unsupported CDC line coding; port=%d", itf);
        return;
    }
    system_state_lock();
    system_state_t *state = system_state_get();
    const bool changed = state->baud_rate != line_coding->bit_rate ||
                         state->data_bits != line_coding->data_bits ||
                         state->stop_bits != line_coding->stop_bits || state->parity != line_coding->parity;
    state->baud_rate = line_coding->bit_rate;
    state->data_bits = line_coding->data_bits;
    state->stop_bits = line_coding->stop_bits;
    state->parity = line_coding->parity;
    system_state_unlock();
    // 同步 BLE 写入可能等待回调，交给事件线程调用 receiver_send_uart_config，避免阻塞 USB 服务。
    if (changed && !data_relay_event_push(RECEIVER_EVENT_SEND_UART_CONFIG)) {
        ESP_LOGW(TAG, "CDC UART configuration event queue full");
    }
}

esp_err_t receiver_usb_init(void)
{
    /* HID 消费线程已由 data_relay_init 启动，USB 回调只复制入中继队列。 */
    const tinyusb_config_t config = {
        .device_descriptor = NULL,
        .string_descriptor = strings,
        .string_descriptor_count = sizeof(strings) / sizeof(strings[0]),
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
        .callback_line_state_changed = on_line_state_changed,
        .callback_line_coding_changed = on_line_coding_changed,
    };
    ret = tusb_cdc_acm_init(&cdc);
    if (ret != ESP_OK) {
        tinyusb_driver_uninstall();
        return ret;
    }
    ESP_LOGI(TAG, "USB CDC-ACM + custom HID initialized");
    return ESP_OK;
}
