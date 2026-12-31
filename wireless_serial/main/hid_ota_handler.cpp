/* HID OTA 帧公共处理：从接收端 data_relay.cpp 的 RECEIVER_HID_FUNC_OTA 分支抽出，
 * OTA 是两端共性功能，接收端与发送端的 HID 消费线程共用同一份处理逻辑。
 * 本模块只依赖顶层 ota.h、usb_device.h 和共享 system_state，不感知设备角色。 */

#include "hid_ota_handler.h"

#include "esp_log.h"
#include "esp_system.h" // esp_restart

#include "ota.h"
#include "usb_device.h"

extern "C" {
#include "system_state.h"
}

#include "safe_thread.h" // SafeThread::sDelay

static const char *TAG = "hid_ota";

extern "C" void hid_ota_handle(uint8_t sub_function_code, const uint8_t *data, uint8_t data_length)
{
    switch (sub_function_code) {
    case RECEIVER_HID_SUB_OTA_START: {
        // 仅接受无数据的开始帧；准备成功后发布系统标志并回复 READY。
        const esp_err_t result = data_length == 0 ? ota_start() : ESP_ERR_INVALID_ARG;
        if (result == ESP_OK) {
            system_state_lock();
            system_state_get()->ota_in_progress = true;
            system_state_unlock();
        }
        usb_device_send_hid(RECEIVER_HID_FUNC_OTA,
            result == ESP_OK ? RECEIVER_HID_SUB_OTA_START : RECEIVER_HID_SUB_OTA_FAILED,
            nullptr, 0);
        break;
    }
    case RECEIVER_HID_SUB_OTA_BLOCK_END: {
        if (data_length != 2 || !ota_is_active()) {
            usb_device_send_hid(RECEIVER_HID_FUNC_OTA, RECEIVER_HID_SUB_OTA_FAILED, nullptr, 0);
            break;
        }
        // 同一块的尾包也按实际长度封口；只有完整入写队列才回复 00，否则清空后重发整块。
        const uint16_t block_length = (static_cast<uint16_t>(data[0]) << 8) | data[1];
        usb_device_ota_pack_status_report(ota_commit_block(block_length) ? RECEIVER_HID_OTA_RECEIVED : RECEIVER_HID_OTA_RETRY);
        break;
    }
    case RECEIVER_HID_SUB_OTA_FINISH: {
        esp_err_t result = ESP_ERR_INVALID_ARG;
        if (data_length == 4) {
            // 固件总长度为四字节大端，不依赖 CPU 字节序或数据对齐。
            const uint32_t image_size = (static_cast<uint32_t>(data[0]) << 24) |
                (static_cast<uint32_t>(data[1]) << 16) |
                (static_cast<uint32_t>(data[2]) << 8) | data[3];
            result = ota_finish(image_size);
        }
        usb_device_send_hid(RECEIVER_HID_FUNC_OTA, result == ESP_OK ? RECEIVER_HID_SUB_OTA_COMPLETE : RECEIVER_HID_SUB_OTA_FAILED, nullptr, 0);
        SafeThread::sDelay(3);
        if (result == ESP_OK){
            esp_restart(); // 重启设备
        }
        break;
    }
    default:
        // 未知子功能码不改变 OTA 状态，也不回复，避免主机误判会话进度。
        break;
    }
}
