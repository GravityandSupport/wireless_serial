#pragma once

// 事件编号逐条入队，不是事件位掩码，不支持按位或组合投递。
#define RECEIVER_EVENT_1 1U // 事件1：预留业务事件，由独立处理函数执行。
#define RECEIVER_EVENT_WRITE_CCCD 2U // 本机事件：向当前连接的配置 CCCD 写入小端 02 00，确认成功后上报 BLE 就绪。
#define RECEIVER_EVENT_WIFI_AP 3U // 本机事件：按当前凭据配置先停后启 AP，成功后通知下发实际 Wi-Fi 凭据。
#define RECEIVER_EVENT_SEND_WIFI_CREDENTIALS 4U // 本机队列事件：读取 AP 实际配置，通过 BLE 先下发 SSID，成功后再下发密码。

// HID 功能码按主功能码及其子功能码连续分组；同值子功能码通过通讯方向区分。
#define RECEIVER_HID_FUNC_BLE 0x2001 // PC↔设备：BLE 扫描、指定地址连接及结果；数据格式由子功能码定义。
#define RECEIVER_HID_SUB_BLE_SCAN 0x01 // PC→设备：无数据，启动扫描；设备→PC：1 字节状态，00 启动、01 完成、02 忙、03 失败。
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 0x02 // 设备→PC：7 字节地址，类型 1 字节 + NimBLE 顺序 MAC 6 字节。
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02 // PC→设备：7 字节待连接地址，类型 1 字节 + MAC 6 字节，保持输入顺序。
#define RECEIVER_HID_SUB_BLE_CONNECT_RESULT 0x03 // 设备→PC：1 字节状态，00 成功、01 失败、02 不匹配将断开、03 已断开。

