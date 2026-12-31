/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

/* 合并固件入口：开机读取角色 GPIO 电平选择接收端/发送端角色，
 * 只初始化当前角色的外设与协议栈；角色 GPIO 电平变化中断直接重启重新选择。 */

#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "usb_device.h"
#include "receiver/data_relay.h"
#include "receiver_connect.h"
#include "receiver_events.h"
#include "receiver_scan.h"
#include "wifi_ap.h"
#include "system_state.h"
#include "nvs_config.h"
#include "host/ble_att.h"
/* 发送端角色专属模块；data_relay 已改名为 transmit_relay 避免符号冲突。
 * 两端存在同名 data_relay.h，这里必须按相对路径显式包含发送端头文件。 */
#include "wifi_station.h"
#include "transmit_uart.h"
#include "transmit_connect.h"
#include "transmitter/data_relay.h"
#include "role_detect.h"

static const char *TAG = "receiver";

static void on_reset(int reason)
{
    receiver_connect_on_reset();
    // wifi_tx_complete(BLE_HS_ENOTSYNCED);
    ESP_LOGW(TAG, "Host reset; reason=%d; waiting for sync", reason);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "identity address rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "BLE host synchronized");
    /* 同步后启动扫描线程，统一处理手动唤醒和无连接时的周期扫描。 */
    receiver_scan_init();
}

static void host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "BLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* 接收端角色初始化：USB CDC/HID + 中继 + BLE 主机（扫描连接发送端）。 */
static void app_init_receiver(void)
{
    /* 提前启动中继 HID 消费线程，确保 USB 启用后的首条命令能被处理。 */
    receiver_relay_init();
    /* HID 任务会访问系统状态及中继队列，必须在二者初始化成功后启用 USB。 */
    ESP_ERROR_CHECK(usb_device_init());
    /* AP 由启动事件开启；BLE 就绪后投递该事件，不再在开机阶段启动 AP。 */

    ESP_ERROR_CHECK(nimble_port_init());
    // ble_npl_event_init(&wifi_tx_event, start_wifi_tx, NULL);
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set("esp_wireless_receive"));
    nimble_port_freertos_init(host_task);
}

/* 发送端角色初始化：Wi-Fi STA 驱动 + 中继消费线程 + UART + BLE 外设广播。
 * USB CDC/HID 仅用于 OTA 固件升级通道；HID 消费线程由 transmit_relay_init 启动。 */
static void app_init_transmitter(void)
{
    ESP_ERROR_CHECK(transmit_wifi_init());
    /* 先建立中继消费线程（含 HID 消费），再启用 USB 和 UART/BLE 生产者。 */
    ESP_ERROR_CHECK(transmit_relay_init());
    ESP_ERROR_CHECK(usb_device_init());
    ESP_ERROR_CHECK(transmit_uart_init());
    ESP_ERROR_CHECK(transmit_connect_init());
}

void app_main(void)
{
    printf("ota state: %d\n", 330);
    /* NVS 用于协议栈底层存储和持久化配置；发送设备列表只保存在 RAM 中。 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 在任何配置消费者启动前，从 NVS 加载独立的配置缓存。
     * 发送端角色不读取该缓存，初始化无副作用，保持无条件执行以最小化分支。 */
    ESP_ERROR_CHECK(nvs_config_init());
    ESP_ERROR_CHECK(system_state_init());
    /* 读取角色 GPIO 电平写入系统状态，并启动电平变化中断→重启监控；
     * 必须在任何角色专属外设初始化之前完成。 */
    ESP_ERROR_CHECK(role_detect_init());

    /* 角色仅由 role_detect_init 写入一次，运行期间不变，免锁读取。 */
    const uint8_t role = system_state_role();

    if (role == DEVICE_ROLE_TRANSMITTER) {
        ESP_LOGI(TAG, "Starting as transmitter");
        app_init_transmitter();
    } else {
        ESP_LOGI(TAG, "Starting as receiver");
        app_init_receiver();
    }
}
