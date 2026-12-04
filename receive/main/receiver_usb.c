#include "receiver_usb.h"
#include "esp_log.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"

static const char *TAG = "receiver_usb";
#define HID_REPORT_SIZE 64

/* Vendor page 0xFF00, usage 1; 64-byte input/output, no Report ID.
 * Host HID APIs may require a leading zero ID byte before the payload.
 */
static const uint8_t report_descriptor[] = {
    0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, HID_REPORT_SIZE,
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
                            sizeof(report_descriptor), 0x03, 0x83, HID_REPORT_SIZE, 10),
};

const uint8_t *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return report_descriptor;
}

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

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, const uint8_t *buffer,
                           uint16_t bufsize)
{
    /* Handles interrupt OUT and control SET_REPORT output transfers. */
    if (instance != 0 || report_id != 0 ||
        (report_type != HID_REPORT_TYPE_OUTPUT && report_type != HID_REPORT_TYPE_INVALID)) {
        return;
    }
    ESP_LOGI(TAG, "HID RX: %u bytes", (unsigned)bufsize);
    if (bufsize > 0) {
        ESP_LOG_BUFFER_HEXDUMP(TAG, buffer, bufsize, ESP_LOG_INFO);
    }
}

static void cdc_rx(int itf, cdcacm_event_t *event)
{
    (void)event;
    uint8_t buffer[64];
    size_t size;
    /* Drain CDC data during verification so the receive FIFO cannot fill up. */
    while (tinyusb_cdcacm_read(itf, buffer, sizeof(buffer), &size) == ESP_OK && size > 0) {
        ESP_LOGI(TAG, "CDC RX: %u bytes", (unsigned)size);
        ESP_LOG_BUFFER_HEXDUMP(TAG, buffer, size, ESP_LOG_INFO);
    }
}

esp_err_t receiver_usb_init(void)
{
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
        .rx_unread_buf_sz = 64,
        .callback_rx = cdc_rx,
    };
    ret = tusb_cdc_acm_init(&cdc);
    if (ret != ESP_OK) {
        tinyusb_driver_uninstall();
        return ret;
    }
    ESP_LOGI(TAG, "USB CDC-ACM + custom HID initialized");
    return ESP_OK;
}
