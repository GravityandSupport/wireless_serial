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

#ifndef H_BLEPRPH_
#define H_BLEPRPH_

#include <stdbool.h>
#include "nimble/ble.h"
#include "host/ble_uuid.h"
#include "modlog/modlog.h"
#include "esp_peripheral.h"
#ifdef __cplusplus
extern "C" {
#endif

extern const ble_uuid128_t gatt_svr_svc_uuid;

struct ble_hs_cfg;
struct ble_gatt_register_ctxt;


/* 属性注册回调，用于查看服务、特征和描述符分配到的句柄。 */
void gatt_svr_register_cb(struct ble_gatt_register_ctxt *ctxt, void *arg);
/* 初始化标准服务和自定义服务；返回 0 表示注册配置成功。 */
int gatt_svr_init(void);

#ifdef __cplusplus
}
#endif

#endif
