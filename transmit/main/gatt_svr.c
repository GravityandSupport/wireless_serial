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

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_mac.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "services/ans/ble_svc_ans.h"
#include "bleprph.h"
#include "wifi_station.h"
#include "data_relay.h"
#include "transmit_config.h"
#include "system_state.h"
#include "../../common/ble_config.h"

static const char *TAG = "gatt_svr";

/* Service UUID: 57550001-65a1-709e-a246-6391b4207d81. */
const ble_uuid128_t gatt_svr_svc_uuid =
    BLE_UUID128_INIT(0x81, 0x7d, 0x20, 0xb4, 0x91, 0x63, 0x46, 0xa2,
                     0x9e, 0x70, 0xa1, 0x65, 0x01, 0x00, 0x55, 0x57);

/* Text values have no terminating NUL on the wire (SSID may contain UTF-8).
 * IPv4 and port writes live in RAM and reset to these defaults on reboot.
 * Port 0 means unconfigured; clients must write a port in 1..65535.
 */
static const char gatt_svr_device_type[] = "esp_transmit";
static char gatt_svr_mac[18];

/* Preserve the original characteristic UUID for the hardware MAC address.
 * MAC:         33333333-2222-2222-1111-111100000000
 * Device type: 33333333-2222-2222-1111-111100000001
 * IPv4:        33333333-2222-2222-1111-111100000002
 * Port:        33333333-2222-2222-1111-111100000003
 * Wi-Fi SSID:  33333333-2222-2222-1111-111100000004 (write only)
 * Wi-Fi pass:  33333333-2222-2222-1111-111100000005 (write only)
 * 通用配置:    33333333-2222-2222-1111-111100000006 (read/write/indicate)
 */
static const ble_uuid128_t gatt_svr_mac_uuid =
    BLE_UUID128_INIT(0x00, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t gatt_svr_device_type_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t gatt_svr_ipv4_uuid =
    BLE_UUID128_INIT(0x02, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t gatt_svr_port_uuid =
    BLE_UUID128_INIT(0x03, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t gatt_svr_wifi_ssid_uuid =
    BLE_UUID128_INIT(0x04, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);
static const ble_uuid128_t gatt_svr_wifi_password_uuid =
    BLE_UUID128_INIT(0x05, 0x00, 0x00, 0x00, 0x11, 0x11, 0x11, 0x11,
                     0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33);

static const ble_uuid128_t gatt_svr_config_uuid = BLE_CONFIG_UUID_INIT;

static int gatt_svc_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_svc_def gatt_svr_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &gatt_svr_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &gatt_svr_device_type_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &gatt_svr_mac_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &gatt_svr_ipv4_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &gatt_svr_port_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &gatt_svr_wifi_ssid_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &gatt_svr_wifi_password_uuid.u,
                .access_cb = gatt_svc_access,
                .flags = BLE_GATT_CHR_F_WRITE,
            },
            {
                .uuid = &gatt_svr_config_uuid.u,
                .access_cb = transmit_config_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_INDICATE,
            },
            { 0 },
        },
    },
    { 0 },
};

/* Copy the complete mbuf chain, reserving space for a local NUL. */
static int gatt_svr_write_text(struct os_mbuf *om, char *dst, uint16_t size)
{
    uint16_t len = OS_MBUF_PKTLEN(om);

    if (len >= size) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (ble_hs_mbuf_to_flat(om, dst, size - 1, NULL) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (memchr(dst, '\0', len) != NULL) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    dst[len] = '\0';
    return 0;
}

/* Require four decimal octets, each containing 1..3 digits and <= 255. */
static bool
gatt_svr_valid_ipv4(const char *text)
{
    for (int octet = 0; octet < 4; ++octet) {
        unsigned value = 0;
        unsigned digits = 0;

        while (*text >= '0' && *text <= '9') {
            value = value * 10 + (*text++ - '0');
            if (++digits > 3 || value > 255) {
                return false;
            }
        }
        if (digits == 0) {
            return false;
        }
        if (octet == 3) {
            return *text == '\0';
        }
        if (*text++ != '.') {
            return false;
        }
    }
    return false;
}

static bool
gatt_svr_valid_port(const char *text)
{
    unsigned port = 0;

    if (*text == '\0') {
        return false;
    }
    while (*text != '\0') {
        if (*text < '0' || *text > '9') {
            return false;
        }
        port = port * 10 + (*text++ - '0');
        if (port > 65535) {
            return false;
        }
    }
    return port != 0;
}

static int
gatt_svc_access(uint16_t conn_handle, uint16_t attr_handle,
                struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    const ble_uuid_t *uuid = ctxt->chr->uuid;
    const char *value;
    char text[16];
    int rc;

    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (ble_uuid_cmp(uuid, &gatt_svr_wifi_ssid_uuid.u) == 0 ||
            ble_uuid_cmp(uuid, &gatt_svr_wifi_password_uuid.u) == 0) {
            return BLE_ATT_ERR_READ_NOT_PERMITTED;
        }
        if (ble_uuid_cmp(uuid, &gatt_svr_device_type_uuid.u) == 0) {
            value = gatt_svr_device_type;
        } else if (ble_uuid_cmp(uuid, &gatt_svr_mac_uuid.u) == 0) {
            value = gatt_svr_mac;
        } else if (ble_uuid_cmp(uuid, &gatt_svr_ipv4_uuid.u) == 0) {
            system_state_lock();
            strcpy(text, system_state_get()->remote_ip);
            system_state_unlock();
            value = text;
        } else if (ble_uuid_cmp(uuid, &gatt_svr_port_uuid.u) == 0) {
            system_state_lock();
            snprintf(text, sizeof(text), "%u", (unsigned)system_state_get()->remote_port);
            system_state_unlock();
            value = text;
        } else {
            return BLE_ATT_ERR_UNLIKELY;
        }
        rc = os_mbuf_append(ctxt->om, value, strlen(value));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        if (ble_uuid_cmp(uuid, &gatt_svr_wifi_ssid_uuid.u) == 0) {
            char ssid[TRANSMIT_WIFI_SSID_MAX_LEN + 1];
            rc = gatt_svr_write_text(ctxt->om, ssid, sizeof(ssid));
            if (rc != 0) return rc;
            system_state_lock();
            memset(system_state_get()->ssid, 0, sizeof(system_state_get()->ssid));
            memcpy(system_state_get()->ssid, ssid, strlen(ssid) + 1);
            system_state_unlock();
            return 0;
        }
        if (ble_uuid_cmp(uuid, &gatt_svr_wifi_password_uuid.u) == 0) {
            char pass[TRANSMIT_WIFI_PASSWORD_MAX_LEN + 1] = {0};
            rc = gatt_svr_write_text(ctxt->om, pass, sizeof(pass));
            if (rc != 0) return rc;
            system_state_lock();
            memset(system_state_get()->pass, 0, sizeof(system_state_get()->pass));
            memcpy(system_state_get()->pass, pass, strlen(pass) + 1);
            system_state_unlock();
            return data_relay_event_push(TRANSMIT_EVENT_WIFI_STA) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ble_uuid_cmp(uuid, &gatt_svr_ipv4_uuid.u) == 0) {
            rc = gatt_svr_write_text(ctxt->om, text, sizeof(text));
            if (rc != 0) {
                return rc;
            }
            if (!gatt_svr_valid_ipv4(text)) {
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
            system_state_lock();
            strcpy(system_state_get()->remote_ip, text);
            system_state_unlock();
            ESP_LOGI(TAG, "IPv4 address set to: %s", text);
            return 0;
        }
        if (ble_uuid_cmp(uuid, &gatt_svr_port_uuid.u) == 0) {
            rc = gatt_svr_write_text(ctxt->om, text, 6);
            if (rc != 0) {
                return rc;
            }
            if (!gatt_svr_valid_port(text)) {
                return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            }
            /* 接收端端口最后写入；更新 UART→UDP 目标，不再生成测试报文。 */
            char ip[16];
            system_state_lock();
            strcpy(ip, system_state_get()->remote_ip);
            system_state_unlock();
            esp_err_t err = data_relay_udp_start(ip, (uint16_t)strtoul(text, NULL, 10));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to start UDP sender; rc=%s", esp_err_to_name(err));
                if (err == ESP_ERR_INVALID_ARG) {
                    return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
                }
                return err == ESP_ERR_NO_MEM ? BLE_ATT_ERR_INSUFFICIENT_RES
                                            : BLE_ATT_ERR_UNLIKELY;
            }
            ESP_LOGI(TAG, "Port set to: %s", text);
            return 0;
        }
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

void
gatt_svr_register_cb(struct ble_gatt_register_ctxt *ctxt, void *arg)
{
    char buf[BLE_UUID_STR_LEN];

    switch (ctxt->op) {
    case BLE_GATT_REGISTER_OP_SVC:
        MODLOG_DFLT(DEBUG, "registered service %s with handle=%d\n",
                    ble_uuid_to_str(ctxt->svc.svc_def->uuid, buf),
                    ctxt->svc.handle);
        break;

    case BLE_GATT_REGISTER_OP_CHR: {
        // 注册时保存全部业务特征值句柄；断连不清除本机 GATT 数据库句柄。
        const ble_uuid_t *uuid = ctxt->chr.chr_def->uuid;
        system_state_lock();
        system_state_t *state = system_state_get();
        if (ble_uuid_cmp(uuid, &gatt_svr_mac_uuid.u) == 0)
            state->ble_mac_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_device_type_uuid.u) == 0)
            state->ble_device_type_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_ipv4_uuid.u) == 0)
            state->ble_ipv4_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_port_uuid.u) == 0)
            state->ble_port_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_wifi_ssid_uuid.u) == 0)
            state->ble_wifi_ssid_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_wifi_password_uuid.u) == 0)
            state->ble_wifi_password_handle = ctxt->chr.val_handle;
        else if (ble_uuid_cmp(uuid, &gatt_svr_config_uuid.u) == 0)
            state->ble_config_handle = ctxt->chr.val_handle;
        system_state_unlock();
        MODLOG_DFLT(DEBUG, "registering characteristic %s with "
                    "def_handle=%d val_handle=%d\n",
                    ble_uuid_to_str(ctxt->chr.chr_def->uuid, buf),
                    ctxt->chr.def_handle,
                    ctxt->chr.val_handle);
        break;
    }

    case BLE_GATT_REGISTER_OP_DSC:
        MODLOG_DFLT(DEBUG, "registering descriptor %s with handle=%d\n",
                    ble_uuid_to_str(ctxt->dsc.dsc_def->uuid, buf),
                    ctxt->dsc.handle);
        break;

    default:
        assert(0);
        break;
    }
}

int
gatt_svr_init(void)
{
    uint8_t mac[6];
    int rc;

    /* Read the factory-programmed eFuse MAC, independent of BLE privacy. */
    if (esp_efuse_mac_get_default(mac) != ESP_OK) {
        MODLOG_DFLT(ERROR, "Failed to read factory MAC address\n");
        return BLE_HS_EUNKNOWN;
    }
    snprintf(gatt_svr_mac, sizeof(gatt_svr_mac), MACSTR, MAC2STR(mac));

    transmit_config_init();
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_ans_init();

    rc = ble_gatts_count_cfg(gatt_svr_svcs);
    if (rc != 0) {
        return rc;
    }
    return ble_gatts_add_svcs(gatt_svr_svcs);
}
