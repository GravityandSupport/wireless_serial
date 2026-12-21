#pragma once

// BLE 通用配置：ASCII 帧头 BLE + 1 字节功能码 + 1 字节数据长度 + 二进制数据。
// 两端共用这些定义；数据长度不含帧头，一个 ATT 值恰好对应一帧，不补零。
#define BLE_CONFIG_HEADER_SIZE 5 // 配置收发：固定头部长度，依次为 BLE、功能码和数据长度。
#define BLE_CONFIG_DATA_MAX 255 // 配置收发：1 字节长度字段允许的最大数据字节数。
#define BLE_CONFIG_FRAME_MAX (BLE_CONFIG_HEADER_SIZE + BLE_CONFIG_DATA_MAX) // 配置收发：完整 ATT 配置帧最多 260 字节。
#define BLE_CONFIG_UUID_INIT BLE_UUID128_INIT(0x06, 0, 0, 0, 0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x22, 0x22, 0x33, 0x33, 0x33, 0x33) // 配置收发：Read/Write/Indicate 特征 UUID 33333333-2222-2222-1111-111100000006。
#define BLE_CONFIG_FUNC_UART 0x01 // 接收端→发送端：7 字节串口参数，依次为大端波特率4字节、数据位/停止位/校验位各1字节；停止位、校验位沿用 USB CDC 编码。
#define BLE_CONFIG_UART_DATA_SIZE 7 // 接收端→发送端：串口配置数据长度，不含 BLE、功能码及长度字段。
#define BLE_CONFIG_STOP_BITS_1 0 // 接收端→发送端串口参数：停止位字段 00 表示 1 位，沿用 USB CDC 编码。
#define BLE_CONFIG_STOP_BITS_1_5 1 // 接收端→发送端串口参数：停止位字段 01 表示 1.5 位，不是浮点数。
#define BLE_CONFIG_STOP_BITS_2 2 // 接收端→发送端串口参数：停止位字段 02 表示 2 位。
#define BLE_CONFIG_PARITY_NONE 0 // 接收端→发送端串口参数：校验位字段 00 表示无校验，沿用 USB CDC 编码。
#define BLE_CONFIG_PARITY_ODD 1 // 接收端→发送端串口参数：校验位字段 01 表示奇校验。
#define BLE_CONFIG_PARITY_EVEN 2 // 接收端→发送端串口参数：校验位字段 02 表示偶校验。
#define BLE_CONFIG_PARITY_MARK 3 // 接收端→发送端串口参数：校验位字段 03 表示 Mark，校验位固定为 1。
#define BLE_CONFIG_PARITY_SPACE 4 // 接收端→发送端串口参数：校验位字段 04 表示 Space，校验位固定为 0。
#define BLE_CONFIG_FUNC_IPV4 0x02 // 发送端→接收端：STA IPv4，4 字节网络序，不是 ASCII 文本。
#define BLE_CONFIG_FUNC_UDP_PORT 0x03 // 发送端→接收端：UDP 监听端口，4 字节无符号大端整数，有效值 1000..9999。

// 事件编号逐条入队，不是事件位掩码，不支持按位或组合投递。
#define RECEIVER_EVENT_1 1U // 事件1：预留业务事件，由独立处理函数执行。
#define RECEIVER_EVENT_WRITE_CCCD 2U // 本机事件：向当前连接的配置 CCCD 写入小端 02 00，确认成功后上报 BLE 就绪。
#define RECEIVER_EVENT_WIFI_AP 3U // 本机事件：按当前凭据配置先停后启 AP，成功后通知下发实际 Wi-Fi 凭据。
#define RECEIVER_EVENT_SEND_WIFI_CREDENTIALS 4U // 本机队列事件：读取 AP 实际配置，通过 BLE 先下发 SSID，成功后再下发密码。
#define RECEIVER_EVENT_SEND_LOCAL_ENDPOINT 5U // 本机事件：向 BLE 对端先写 AP IPv4 文本，再写本地 UDP 端口文本，不含结尾 NUL。
#define RECEIVER_EVENT_START_UDP 6U // 本机事件：快照系统状态中的本地端口和远端地址，在中继事件线程初始化 UDP。
#define RECEIVER_EVENT_CONNECT_BLE 7U // 本机事件：连接 await_ble_mac 保存的地址，失败时通过 HID 上报连接结果。
#define RECEIVER_EVENT_SCAN_BLE 8U // 本机事件：启动一次 2500 ms BLE 扫描，通过 HID 上报启动状态。
#define RECEIVER_EVENT_START_BLE_RECEIVE 9U // 本机事件：等待旧 BLE 接收线程停止后重新启动，保留已入队的数据。
#define RECEIVER_EVENT_SEND_UART_CONFIG 10U // 本机事件：读取最新 CDC 串口参数，通过 BLE 01/07 下发；事件线程等待写入结果，USB 回调不等待。

// HID 功能码按主功能码及其子功能码连续分组；同值子功能码通过通讯方向区分。
#define RECEIVER_HID_FUNC_BLE 0x2001 // PC↔设备：BLE 扫描、指定地址连接及结果；数据格式由子功能码定义。
#define RECEIVER_HID_SUB_BLE_SCAN 0x01 // PC→设备：无数据，启动扫描；设备→PC：1 字节状态，00 启动、01 完成、02 忙、03 失败。
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 0x02 // 设备→PC：7 字节地址，类型 1 字节 + NimBLE 顺序 MAC 6 字节。
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02 // PC→设备：7 字节待连接地址，类型 1 字节 + MAC 6 字节，保持输入顺序。
#define RECEIVER_HID_SUB_BLE_CONNECT_RESULT 0x03 // 设备→PC：1 字节状态，00 成功、01 失败、02 不匹配将断开、03 已断开。

