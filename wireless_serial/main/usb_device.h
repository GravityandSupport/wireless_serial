#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "receiver_def.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 两端共用的 USB 设备模块（原 receiver/receiver_usb.c 上移至顶层，并并入
 * 原 usb_bridge.cpp 的角色分发逻辑）：TinyUSB 驱动安装、CDC/HID 回调集中于此，
 * 回调按 system_state_t.device_role 把数据及线路事件直接转交当前角色的中继接口。 */

#define RECEIVER_HID_REPORT_SIZE 64 /* 固定 HID 报告字节数，无 Report ID；有效帧后的字节补零。 */
#define RECEIVER_HID_HEADER_SIZE 6  /* 帧头 2 + 主功能码 2 + 子功能码 1 + 数据长度 1。 */
#define RECEIVER_HID_MAX_DATA_SIZE (RECEIVER_HID_REPORT_SIZE - RECEIVER_HID_HEADER_SIZE) /* 单帧最多 58 字节数据。 */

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
/* PC→设备：开始 OTA，无数据；设备→PC：准备完成，同样无数据。 */
#define RECEIVER_HID_SUB_OTA_START 0x01
/* PC→设备：结束 OTA，4 字节大端固件总长度；等最后一包确认后发送。 */
#define RECEIVER_HID_SUB_OTA_FINISH 0x02
/* 设备→PC：逐块回复 1 字节，00 已入写队列、01 重发当前整个块（最多 2048 字节）。 */
#define RECEIVER_HID_SUB_OTA_STATUS 0x03
/* 设备→PC：OTA 失败主动上报，无数据；主机必须停止上传，不能当作单包重发。 */
#define RECEIVER_HID_SUB_OTA_FAILED 0x04
/* PC→设备：当前块发送完成，数据为 2 字节大端长度（1..2048），设备校验后回复 2010/03。 */
#define RECEIVER_HID_SUB_OTA_BLOCK_END 0x05
/* 设备→PC：OTA 校验完成并设置启动分区，无数据；同值子功能码按方向区分。 */
#define RECEIVER_HID_SUB_OTA_COMPLETE 0x05
#define RECEIVER_HID_OTA_READY 0x00    /* 准备完成，累计长度为零，主机可发送首包。 */
#define RECEIVER_HID_OTA_RECEIVED 0x00 /* 1 字节逐块回复：已进入写入队列，可发送下一块。 */
#define RECEIVER_HID_OTA_RETRY 0x01    /* 1 字节逐块回复：本块未入队，PC 必须原样重发整个块并再次封口。 */
#define RECEIVER_HID_OTA_SUCCESS 0x02  /* 总长度和镜像校验通过，已设置下次启动分区。 */
#define RECEIVER_HID_OTA_FAILED 0x03   /* 会话失败，主机停止发送，不自动重发。 */
#define RECEIVER_HID_OTA_BUSY 0x04     /* 已有会话，拒绝重复开始。 */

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
 * true 仅表示报告已提交给 USB 协议栈，不表示 PC 已收到或处理。
 * 长度超过 58、非零长度配 NULL、USB 未就绪/端点忙或提交失败均返回 false。
 * 不等待、不重试、不分包；调用方按需重试。
 */
bool usb_device_send_hid(uint16_t function_code, uint8_t sub_function_code,
                         uint8_t *data, uint8_t data_length);

/* 逐包回复：status 为 00 接收成功、01 重发；只提交一次报告，端点忙时返回 false。 */
bool usb_device_ota_pack_status_report(uint8_t status);

/* 开机调用一次；必须在 role_detect_init 之后、USB 生产者启用之前调用。
 * 原生 USB：GPIO19 D-，GPIO20 D+。按系统状态中的角色初始化不同接口：
 * 产品名/序列号字符串按角色区分（Receiver/Transmitter），便于 PC 侧枚举识别；
 * 接口组合两端均为 CDC + HID —— CDC 在发送端承载 OTA 固件字节、在接收端承载业务数据，
 * HID 两端均承载控制命令，任何一端都不能省略；
 * CDC 线路事件回调仅接收端注册：发送端 UART 参数来自接收端 BLE 下发，DTR/RTS 无业务用途。 */
esp_err_t usb_device_init(void);

#ifdef __cplusplus
}
#endif
