# 设备与 PC 自定义 USB HID 通讯协议

本表记录用户于 2026-12-05 提供的协议，后续新增功能在此追加。
主机指 PC，设备指接收端。所有报文字节以十六进制表示。

## 帧结构

| 偏移 | 字段 | 长度 | 约定 |
| --- | --- | --- | --- |
| 0 | 帧头 | 2 字节 | 固定 `AA 55` |
| 2 | 功能码 | 2 字节 | 高字节在前，例如 `20 01` 表示 `0x2001` |
| 4 | 子功能码 | 1 字节 | 见功能表 |
| 5 | 数据长度 | 1 字节 | 数据内容 N 的字节数 |
| 6 | 数据内容 | N 字节 | 按功能定义 |

有效协议帧长为 `6 + N`。用户原说明为“剩下的数据长度，不包含帧头和长度字节”，
但给出的无数据报文长度为 `00`、单字节状态报文长度为 `01`；本实现按示例采用
“长度仅计算数据内容”的解释，功能码和子功能码不计入长度。

当前 USB HID 描述符采用固定 64 字节 Input/Output 报告，无 Report ID。
每个报告容纳一帧，`0 <= N <= 58`；有效帧后的字节补 `00`，补零不计入长度。
当前发送接口不分包，超过 58 字节直接拒绝。某些 PC HID API 要求在报告前额外
传入值为 `00` 的 Report ID 参数字节，该字节不属于本协议帧或上述 64 字节。

## 功能表

| 方向 | 功能码 | 子功能码 | 数据长度 | 数据内容 | 含义 / 报文示例 |
| --- | --- | --- | --- | --- | --- |
| 主机 → 设备 | `2001` | `01` | `00` | 无 | 启动一次蓝牙扫描：`AA 55 20 01 01 00` |
| 设备 → 主机 | `2001` | `01` | `01` | `00` | 扫描启动成功：`AA 55 20 01 01 01 00` |
| 设备 → 主机 | `2001` | `01` | `01` | `01` | 扫描完成：`AA 55 20 01 01 01 01` |
| 设备 → 主机 | `2001` | `01` | `01` | `02` | 启动失败，当前正在扫描，重复启动：`AA 55 20 01 01 01 02` |
| 设备 → 主机 | `2001` | `01` | `01` | `03` | 启动扫描失败：`AA 55 20 01 01 01 03` |
| 设备 → 主机 | `2001` | `02` | `N` | 发现设备的 addr | `AA 55 20 01 02 N xx`；成功存储设备后上报 |
| 主机 → 设备 | `2001` | `02` | `N` | 待连接设备的 addr | 请求连接指定蓝牙：`AA 55 20 01 02 N xx` |
| 设备 → 主机 | `2001` | `03` | `01` | `00` | 蓝牙连接成功：`AA 55 20 01 03 01 00` |
| 设备 → 主机 | `2001` | `03` | `01` | `01` | 蓝牙连接失败：`AA 55 20 01 03 01 01` |
| 设备 → 主机 | `2002` | `01` | `00` | 无 | AP 启动成功：`AA 55 20 02 01 00` |
| 设备 → 主机 | `2002` | `02` | `N` | 连入 Wi-Fi 的设备 MAC 地址 | `AA 55 20 02 02 N xx` |

## 待明确的地址约定

- 用户已更正扫描结果子功能码为 `02`、连接结果子功能码为 `03`。
  `02` 在设备→主机方向表示发现设备，在主机→设备方向表示连接请求，按方向区分。
- 当前扫描结果 addr 采用 7 字节：地址类型 1 字节 + `val[0..5]` 共 6 字节，
  MAC 使用 NimBLE 低字节在前顺序，显式序列化，不发送结构体填充。
  指定地址连接的业务解析尚未接入，后续需与此地址约定对齐。
- Wi-Fi MAC 的长度、编码及字节顺序尚未确定。

## 固件发送接口

声明及功能码宏位于 `receive/main/receiver_usb.h`，实现位于 `receive/main/receiver_usb.c`：

```c
esp_err_t receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code,
                               uint8_t *data, uint8_t data_length);
```

| 返回值 | 含义 |
| --- | --- |
| `ESP_OK` | 报告已提交 USB 协议栈，不代表 PC 已接收或处理 |
| `ESP_ERR_INVALID_ARG` | 数据超过 58 字节，或非零长度时数据指针为 NULL |
| `ESP_ERR_INVALID_STATE` | USB HID 未就绪或 IN 端点忙 |
| `ESP_FAIL` | USB HID 报告提交失败 |

普通任务调用，不可在 ISR 中使用。接口不等待端点、不自动重试。
例如上报扫描启动成功：

```c
uint8_t status = 0x00;
esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
```

AP 启动成功的无数据上报：

```c
esp_err_t rc = receiver_usb_send_hid(RECEIVER_HID_FUNC_WIFI, RECEIVER_HID_SUB_WIFI_AP_STARTED, NULL, 0);
```

功能码宏按主功能及所属子功能分组定义：

```c
#define RECEIVER_HID_FUNC_BLE 0x2001
#define RECEIVER_HID_SUB_BLE_SCAN 0x01
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 0x02
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02
#define RECEIVER_HID_SUB_BLE_CONNECT_RESULT 0x03

#define RECEIVER_HID_FUNC_WIFI 0x2002
#define RECEIVER_HID_SUB_WIFI_AP_STARTED 0x01
#define RECEIVER_HID_SUB_WIFI_DEVICE_CONNECTED 0x02
```

## 固件接收处理

`receive/main/receiver_usb.c` 中的 `HID_RECEIVE_DATA_COUNT` 定义接收缓冲数量，
当前为 6。每个 `hid_receive_data_context` 元素保存报告、实际接收长度和 `use` 标记。
`use == 0` 才可写入；写入后置 1，处理任务取走数据后置 0。按环形下标保持接收顺序，
缓冲满时丢弃新报告并记录日志，不覆盖未取走的数据。

`tud_hid_set_report_cb()` 入队前先检查至少包含两个字节且帧头为 `AA 55`，
不满足则直接返回，不占用缓冲、不发送任务通知；复制报告后通过任务通知唤醒 `hid_receive_task()`。
处理任务一次唤醒后取完所有待处理报告，校验帧头和数据长度，允许报告尾部填充，
然后先 `switch` 主功能码，再 `switch` 子功能码；命令分支集中在该任务中。
`0x2001/0x01` 扫描命令通过事件触发扫描，状态使用子功能码 `01` 回复，
成功存储的设备地址使用子功能码 `02` 上报。连接请求仍为 `0x2001/0x02`，
连接业务及结果自动回复尚未接入，结果应使用子功能码 `03`；`0x2002` 仅用于设备上报。

## PC 命令工具

`host_pc/hid_sender.py` 提供交互命令 `ble_scan`、`ble_connect <addr>`、
`help`、`quit/exit`，取消原来的周期测试发送。`send_hid()` 为统一发送接口，
`parse_report()` 校验输入帧，`handle_received_report()` 按主功能码及子功能码
集中处理设备上报。输入线程等待命令，主线程串行读写 HID，等待输入时仍可接收。

当前 `ble_connect` 的 addr 参数是十六进制原始字节，例如 `01:23:45:67:89:AB`，
将按输入顺序直接发送，不反转、不附加地址类型；这只是原始数据入口，不改变上述
连接业务尚未接入的状态。接收子功能码 `01` 按扫描状态解释，`02` 显示原始 addr，
`03` 按连接结果解释，不再根据数据长度猜测扫描状态与设备地址。
详细命令及无需硬件的测试方法见 `host_pc/README.md`。
