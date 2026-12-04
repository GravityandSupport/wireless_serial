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
#include "receiver.h"
#include "receiver_usb.h"
#include "receiver_connect.h"
#include "receiver_events.h"
#include "receiver_scan.h"
#include "wifi_credentials.h"
#include "wifi_ap.h"
#include "system_state.h"
#include "host/ble_att.h"

static const char *TAG = "receiver";

static void on_reset(int reason)
{
    system_state_lock();
    system_state_t *state = system_state_get();
    state->ble_host_ready = false;
    state->scan_running = false;
    system_state_unlock();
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
    system_state_lock();
    system_state_get()->ble_host_ready = true;
    system_state_unlock();
    ESP_LOGI(TAG, "BLE host synchronized");
    /* 调试阶段：每次主机同步后扫描一次。 */
    rc = ble_scan_once(5000);
    if (rc != 0) {
        ESP_LOGW(TAG, "Debug scan request failed; rc=%d", rc);
    }
}

static void host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "BLE host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    ESP_ERROR_CHECK(receiver_usb_init());
    /* NVS 用于协议栈底层存储；发送设备列表本身只保存在 RAM 中。 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(system_state_init());
    ESP_ERROR_CHECK(receiver_events_init());
    /* 调试阶段：BLE 扫描/连接之前先启动 AP，使用与下发给发送端相同的配置。
     * TODO: 正式流程移到专门的消息处理入口，由消息触发 AP 广播。
     * Wi-Fi 启动可能阻塞，必须释放系统状态锁后调用。
     */
    char ap_ssid[WIFI_SSID_MAX + 1];
    char ap_pass[WIFI_PASSWORD_MAX + 1];
    system_state_lock();
    const system_state_t *state = system_state_get();
    memcpy(ap_ssid, state->ssid, sizeof(ap_ssid));
    memcpy(ap_pass, state->pass, sizeof(ap_pass));
    system_state_unlock();
    ESP_ERROR_CHECK(receiver_wifi_ap_start(ap_ssid, ap_pass));
    memset(ap_pass, 0, sizeof(ap_pass));

    ESP_ERROR_CHECK(nimble_port_init());
    receiver_scan_init();
    receiver_connect_init();
    // ble_npl_event_init(&wifi_tx_event, start_wifi_tx, NULL);
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set("esp_wireless_receive"));
    nimble_port_freertos_init(host_task);
}
