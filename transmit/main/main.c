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

#include "nvs_flash.h"
#include "system_state.h"
#include "wifi_station.h"
#include "data_relay.h"
#include "transmit_uart.h"
#include "transmit_connect.h"

void app_main(void)
{
    /* NVS 供底层协议栈使用，业务凭据和端点仍只保存在 RAM。 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(system_state_init());
    ESP_ERROR_CHECK(transmit_wifi_init());
    /* 先建立中继消费线程，再开启 UART 和 BLE 生产者。 */
    ESP_ERROR_CHECK(transmit_relay_init());
    ESP_ERROR_CHECK(transmit_uart_init());
    ESP_ERROR_CHECK(transmit_connect_init());
}
