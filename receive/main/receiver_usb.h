#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#define RECEIVER_HID_REPORT_SIZE 64 /* 固定 HID 报告字节数，无 Report ID；有效帧后的字节补零。 */
#define RECEIVER_HID_HEADER_SIZE 6  /* 帧头 2 + 主功能码 2 + 子功能码 1 + 数据长度 1。 */
#define RECEIVER_HID_MAX_DATA_SIZE (RECEIVER_HID_REPORT_SIZE - RECEIVER_HID_HEADER_SIZE) /* 单帧最多 58 字节数据。 */

/* 主功能码：BLE 扫描、指定地址连接及其结果上报。 */
#define RECEIVER_HID_FUNC_BLE 0x2001
/* PC→设备：启动一次扫描，无数据；设备→PC：单字节扫描状态。
 * 状态：00 启动成功，01 扫描完成，02 重复启动，03 启动失败。
 */
#define RECEIVER_HID_SUB_BLE_SCAN 0x01
/* 设备→PC：发现设备，上报 addr；当前数据为地址类型 1 字节 + NimBLE 顺序 MAC 6 字节。 */
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 0x02
/* PC→设备：发送待连接的 BLE 地址；与设备上报的 02 通过通讯方向区分。 */
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02
/* 设备→PC：单字节连接状态，00 成功，01 失败，02 设备不匹配将断开，03 已断开。 */
#define RECEIVER_HID_SUB_BLE_CONNECT_RESULT 0x03

/* 主功能码：PC→设备设置 AP 参数；设备→PC 上报 AP 状态及接入设备信息。 */
#define RECEIVER_HID_FUNC_WIFI 0x2002
/* PC→设备：1 字节凭据模式，00 使用开机随机值，01 使用自定义 SSID/密码。 */
#define RECEIVER_HID_SUB_WIFI_AP_DEFAULT 0x01
/* PC→设备：SSID 原始 UTF-8 字节，长度 1..32，不包含结尾 NUL。 */
#define RECEIVER_HID_SUB_WIFI_SET_SSID 0x02
/* PC→设备：密码原始字节，空密码或 8..58 字节；单帧数据最多 58 字节。 */
#define RECEIVER_HID_SUB_WIFI_SET_PASS 0x03
/* 设备→PC：AP 启动成功，数据长度为 0，无数据内容。 */
#define RECEIVER_HID_SUB_WIFI_AP_STARTED 0x01
/* 设备→PC：有设备成功接入 Wi-Fi，数据为该设备 MAC 地址（编码待明确）。 */
#define RECEIVER_HID_SUB_WIFI_DEVICE_CONNECTED 0x02

/* 主功能码：HID 控制 OTA 会话及流控，固件原始字节由 PC→设备 CDC 传输。 */
#define RECEIVER_HID_FUNC_OTA 0x2010
/* PC→设备：开始 OTA，无数据；设备准备好后通过 STATUS 授予 CDC 发送额度。 */
#define RECEIVER_HID_SUB_OTA_START 0x01
/* PC→设备：结束 OTA，4 字节大端固件总长度，不含任何 HID/CDC 封装。 */
#define RECEIVER_HID_SUB_OTA_FINISH 0x02
/* 设备→PC：3 字节，状态 1 字节 + 本次新增 CDC 额度 2 字节（大端）。 */
#define RECEIVER_HID_SUB_OTA_STATUS 0x03
#define RECEIVER_HID_OTA_READY 0x00   /* 设备→PC：可以发送，后两字节为本次新增额度。 */
#define RECEIVER_HID_OTA_PAUSED 0x01  /* 设备→PC：正在写入，额度为零，PC 等待下一次 READY。 */
#define RECEIVER_HID_OTA_SUCCESS 0x02 /* 设备→PC：校验通过并设置下次启动分区，额度为零，不自动重启。 */
#define RECEIVER_HID_OTA_FAILED 0x03  /* 设备→PC：本轮失败，额度为零，需重新开始并从文件头发送。 */
#define RECEIVER_HID_OTA_BUSY 0x04    /* 设备→PC：已有 OTA，拒绝重复开始；不改变原会话及额度。 */

#define RECEIVER_HID_AP_AUTO_CREDENTIALS 0x00   /* 设备开机随机生成 SSID 和密码，各 8 字符。 */
#define RECEIVER_HID_AP_CUSTOM_CREDENTIALS 0x01 /* 使用主机配置的自定义 SSID 和密码。 */

/* 扫描单字节回复状态；仅 ble_gap_disc 返回 0 才能上报启动成功。 */
#define RECEIVER_HID_SCAN_STARTED 0x00   /* 扫描已实际启动。 */
#define RECEIVER_HID_SCAN_COMPLETED 0x01 /* 扫描完成。 */
#define RECEIVER_HID_SCAN_BUSY 0x02      /* 扫描事件已排队或正在扫描，拒绝重复启动。 */
#define RECEIVER_HID_SCAN_FAILED 0x03    /* 状态不允许、事件投递失败或扫描启动失败。 */

/* BLE 连接状态，通过 RECEIVER_HID_SUB_BLE_CONNECT_RESULT 上报。 */
#define RECEIVER_HID_CONNECT_SUCCESS 0x00      /* 全部目标特征发现成功，设备匹配。 */
#define RECEIVER_HID_CONNECT_FAILED 0x01       /* 连接请求失败。 */
#define RECEIVER_HID_CONNECT_MISMATCH 0x02     /* 设备不匹配，将主动断开连接。 */
#define RECEIVER_HID_CONNECT_DISCONNECTED 0x03 /* 已收到当前连接的 DISCONNECT 事件。 */

/* 普通任务调用，不可在 ISR 中调用；通过 USB HID 向 PC 发送协议帧。
 * 帧格式：AA 55 功能码高字节 功能码低字节 子功能码 数据长度 数据，尾部补零。
 * data_length 为数据内容字节数；为 0 时 data 可以为 NULL。
 * ESP_OK 仅表示报告已提交给 USB 协议栈，不表示 PC 已收到或处理。
 * 长度超过 58 或非零长度配 NULL 返回 ESP_ERR_INVALID_ARG；
 * USB 未就绪/端点忙返回 ESP_ERR_INVALID_STATE；提交失败返回 ESP_FAIL。
 * 不等待、不重试、不分包；调用方按需重试。
 */
esp_err_t receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code,
                               uint8_t *data, uint8_t data_length);

/* 普通任务中通过 CDC 发送原始字节，不可在 ISR 或 TinyUSB 回调中阻塞调用。
 * timeout_ticks 是整次调用的总预算（含等待发送锁），使用 pdMS_TO_TICKS(ms) 转换；
 * 0 只尝试一次，portMAX_DELAY 永久等待发送完成，但发生错误仍立即返回。
 * ESP_ERR_NOT_FINISHED 是正常的忙状态，会继续等待，不作为错误返回。
 * queued 可为 NULL；非 NULL 时返回本次实际入队字节数，超时/错误后不得重发这部分。
 * length 为 0 时只 flush 已入队数据，data 可为 NULL；用于入队完成后继续等待 flush。
 * ESP_OK 表示全部入队且 CDC 软件发送队列已排空，不代表 PC 应用已收到数据。
 * 参数错误返回 ESP_ERR_INVALID_ARG，未初始化/USB 未就绪返回 ESP_ERR_INVALID_STATE，
 * 等待超时返回 ESP_ERR_TIMEOUT，其他发送错误原样返回；并发调用通过内部锁串行化。
 */
esp_err_t receiver_usb_send_cdc(const uint8_t *data, size_t length,
                               TickType_t timeout_ticks, size_t *queued);

/* Call once at boot. Native USB: GPIO19 D-, GPIO20 D+.
 * Creates the HID receive task before enabling USB. OUT reports are buffered
 * in six slots and processed in order; new reports are dropped when full.
 */
esp_err_t receiver_usb_init(void);
