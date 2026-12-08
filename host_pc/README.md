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
| `ble_ap_default 0/1` | 0 使用开机生成的凭据，1 使用自定义凭据 | `AA 55 20 02 01 01 x` |
| `ble_ssid my_ap` | 设置自定义 SSID，UTF-8 长度 1..32 字节 | `AA 55 20 02 02 05 6D 79 5F 61 70` |
| `ble_pass Abc12!@#` | 设置自定义密码，8..58 字节；不带参数表示空密码 | `AA 55 20 02 03 08 41 62 63 31 32 21 40 23` |
| `ota_write COM5 xxx.bin` | 自动通过 HID 开始、按额度通过 CDC 上传并结束校验 | `2010/01` + CDC 原始字节 + `2010/02` |
| `help` | 显示帮助 | 不发送 |
| `quit` / `exit` | 退出 | 不发送 |

地址支持 `0123456789AB`、`01:23:45:67:89:AB`、`01-23-45-67-89-AB`
和 `01 23 45 67 89 AB`。输入作为十六进制原始数据按顺序发送，不转为 ASCII，
不反转字节，也不自动附加 BLE 地址类型。地址的线上编码仍待明确，因此暂不限定为
六字节或七字节，仅检查原始数据为 1..58 字节。请勿直接假定与 NimBLE 结构体一致。

## 接收及复用接口

AP 不再开机启动；BLE 特征发现成功后触发 AP 启动事件，先停旧 AP，再按当前配置启动。
默认使用设备开机生成的 8 位 SSID 和 8 位密码，字符范围为可见 ASCII `!`～`~`。
若使用自定义配置，先执行 `ble_ssid`、`ble_pass`、`ble_ap_default 1`，再连接 BLE 设备。
三个配置命令只更新参数，下一次 AP 事件生效，未定义配置确认回复。
本地端口自动生成四位数并复用，不修改 UDP 收发实现。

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

## 接收端 OTA 控制

推荐直接使用自动上传命令，无需手动执行 `ota_start` 或 `ota_finish`：

```text
ota_write COM5 receive\build\blecent.bin
ota_write COM12 "D:\firmware dir\接收端.bin"
```

串口号选择同一个接收端的 CDC 串口，文件选择接收端应用 bin。
路径可以是相对路径或绝对路径，包含空格时可以加双引号，Windows 反斜杠原样保留。
首次使用前运行 `python -m pip install -r host_pc/requirements.txt`，安装 `hidapi` 和 `pyserial`。

命令先打开文件和串口，再自动发送开始命令；按设备授予的额度发送，每窗最多 4096 字节，
串口部分写入只续写剩余后缀。上传期间在主线程持续读取 HID 流控，其他交互命令排队。
进度中的“已提交”表示交给串口驱动，只有收到设备 SUCCESS 才显示上传成功。
最后自动发送固件总长度并等待校验结果；设备校验成功后会自动重启运行新固件。
串口参数为 115200、8N1，关闭软件/硬件流控；本协议的发送节奏由 HID 额度决定。

每次串口写入最多等待 5 秒，等待设备状态最多 45 秒；超时、设备失败或写入异常立即停止，
不会自动重试可能已经部分入队的数据。上传中断后，等待设备旧会话超时清理，再重新执行命令。

下面两个命令保留给手动调试：

`ota_start` 发送 `AA 55 20 10 01 00`。等待设备 READY 上报后，PC 才能通过 CDC
发送原始应用 bin；每次 READY 新增最多 4096 字节额度，额度用完立即停止，等待下一次
READY。不能等到 PAUSED 才停，也不能向串口预先排队整个文件。

文件全部提交 CDC 后，输入 `ota_finish <固件总字节数>`（十进制），例如
`ota_finish 1048576`。尾部不足 4096 字节不补零，直接结束；设备校验成功后会自动重启。
工具会显示 OTA 状态和额度。
发送期间超额、长度不符、写入/校验失败或空闲超过 30 秒会终止本轮，需从头开始。

## 设备选择与验证

```powershell
python host_pc/hid_sender.py --list
python host_pc/hid_sender.py --vid 0x303A --pid 0x4005 --serial receiver-test
python -m unittest discover -s host_pc -p "test_*.py" -v
```

多个接收端使用相同测试序列号时，请只连接一个。安装的是 `hidapi` 包，代码导入名是
`hid`，不要安装另一个名为 `hid` 的包。测试使用模拟设备，不需要安装 hidapi 或插入 USB。
协议完整记录见 `docs/usb_hid_protocol.md`。
