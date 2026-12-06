# Python HID 上位机命令工具

在工程根目录运行（Python 3.10 或以上）：

```powershell
python -m pip install -r host_pc/requirements.txt
python host_pc/hid_sender.py
```

连接接收端原生 USB（GPIO19 D- / GPIO20 D+）。程序默认匹配 VID=0x303A、
PID=0x4005、Usage Page=0xFF00、Usage=1，打开后等待输入，同时接收设备上报。
已取消每秒无限发送和 `--message` 参数。输入 `quit` / `exit` 或按 Ctrl+C 退出。
设备断开、读取或写入失败时结束程序，重新连接后再次运行。

## 交互命令

| 命令 | 含义 | 有效协议帧示例（不含 HIDAPI ID 和尾部填充） |
| --- | --- | --- |
| `ble_scan` | 启动一次蓝牙扫描 | `AA 55 20 01 01 00` |
| `ble_connect 01:23:45:67:89:AB` | 发送待连接地址的原始字节 | `AA 55 20 01 02 06 01 23 45 67 89 AB` |
| `help` | 显示帮助 | 不发送 |
| `quit` / `exit` | 退出 | 不发送 |

地址支持 `0123456789AB`、`01:23:45:67:89:AB`、`01-23-45-67-89-AB`
和 `01 23 45 67 89 AB`。输入作为十六进制原始数据按顺序发送，不转为 ASCII，
不反转字节，也不自动附加 BLE 地址类型。地址的线上编码仍待明确，因此暂不限定为
六字节或七字节，仅检查原始数据为 1..58 字节。请勿直接假定与 NimBLE 结构体一致。

## 接收及复用接口

- `build_report(function_code, sub_function_code, data=b"")`：按协议组帧，
  主功能码大端，补零到 64 字节，返回带零 Report ID 的 65 字节 HIDAPI 写入数据。
- `send_hid(device, function_code, sub_function_code, data=b"")`：统一写入接口，
  检查是否完整写入并打印 TX。完成写入不代表设备业务操作成功。
- `parse_report(report)`：解析无 Report ID 的 Input 报告，校验帧头、实际长度和
  数据长度；返回主功能码、子功能码、有效数据，保留数据内部的零并忽略尾部填充。
- `handle_received_report(report)`：先按主功能码、再按子功能码分支，显示扫描状态、
  扫描设备数据、蓝牙连接结果、AP 启动及 Wi-Fi 设备接入信息，未知功能显示原始数据。

输入线程只负责等待输入和投递命令，所有 HID 读写在主线程中串行执行；读取超时为
100 ms，输入等待期间仍能接收报告。无效输入不会发送，无效报告会丢弃并提示。

扫描及连接状态上报已接入：连接结果 `00` 成功、`01` 失败、`02` 设备不匹配将断开、`03` 已断开。
设备回复使用子功能码 `01` 表示扫描状态，`02` 表示发现设备的 addr，
`03` 表示连接结果；PC 的连接请求仍使用 `02`，通过通讯方向区分。
扫描 addr 当前为地址类型 1 字节 + NimBLE 顺序 MAC 6 字节，PC 保持原始字节显示；
不改变既有地址数据，不做额外的顺序转换。

## 设备选择与验证

```powershell
python host_pc/hid_sender.py --list
python host_pc/hid_sender.py --vid 0x303A --pid 0x4005 --serial receiver-test
python -m unittest discover -s host_pc -p "test_*.py" -v
```

多个接收端使用相同测试序列号时，请只连接一个。安装的是 `hidapi` 包，代码导入名是
`hid`，不要安装另一个名为 `hid` 的包。测试使用模拟设备，不需要安装 hidapi 或插入 USB。
协议完整记录见 `docs/usb_hid_protocol.md`。
