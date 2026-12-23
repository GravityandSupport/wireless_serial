# Python 串口测试与 HID 上位机工具

## 双串口收发、延时和丢数据测试

安装依赖后，在工程根目录运行（先关闭占用测试串口的工具）：

```powershell
python -m pip install -r host_pc/requirements.txt
python host_pc/serial_link_test.py COM10 COM15
```

第一个参数为串口 A，第二个为串口 B；例如 A 是接收端原生 CDC，B 是发送端 USB-TTL。
默认 115200、8N1、无流控，先 A→B 再 B→A，各发 100 帧，每帧 256 字节负载，
每帧 write 后等待 30 ms，发送结束后最多等待 3 秒。打开串口会置位 DTR，并等待 1 秒让
CDC 参数同步到发送端；需保证链路已经建立，不要同时运行 OTA。正常退出、异常和 Ctrl+C 都会关闭串口。

```powershell
# 指定帧数、负载长度和波特率
python host_pc/serial_link_test.py COM10 COM15 --baud 115200 --count 1000 --size 64
# 只测发送端 TTL → 接收端 CDC
python host_pc/serial_link_test.py COM10 COM15 --direction b-to-a
# 连续发送压力测试；较长等待时间给操作系统发送队列留出排空时间
python host_pc/serial_link_test.py COM10 COM15 --count 1000 --size 256 --interval 0 --timeout 15
python host_pc/serial_link_test.py --help
```

统计包括有效帧、未收到或未通过校验帧、CRC/长度错误候选、重复、乱序、异常数据、
原始读写字节数、净字节缺口，以及整帧延时的 min/avg/P50/P95/max。
每帧有 22 字节测试头和校验开销，不改变设备协议；串口拆包、合包不影响解析。
延时从本机调用 write 前计时，到另一串口 read 收齐帧，包含 USB/驱动排队、UART 发送、
无线转发及 Python 调度，并非纯无线延时；没有有效帧时不计算延时。
CRC 失败表示候选帧损坏，重新同步后继续统计；超时内未完整校验的帧统一列为缺失或损坏。
净字节缺口是成功 write 字节数减原始接收字节数（下限 0），不能区分等长错字或丢失与重复抵消，
不能当作精确的丢字符数。串口 write 超时后实际写出量可能未知，该情况直接报错停止本方向。
连续发送可能超过设备队列吞吐，超时也可能包括尚在排队的数据，调整间隔和等待时间后可对照复测。
当前为顺序双向测试，不是同时全双工压力测试；二进制校验要求 8 数据位。
退出码 0 表示全部通过，1 表示数据测试失败，2 表示参数/串口错误，130 表示用户中止。

无需硬件的脚本回归测试：

```powershell
python -m unittest discover -s host_pc -p test_serial_link_test.py -v
```

## HID 工具启动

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
| `ble_wifi my_ap Abc12!@#` | 一次输入 SSID、密码，依次发送两帧；SSID 为 1..32 UTF-8 字节，密码为空或 8..58 字节 | 先 `AA 55 20 02 02 05 6D 79 5F 61 70`，再 `AA 55 20 02 03 08 41 62 63 31 32 21 40 23` |
| `ota_write COM5 xxx.bin` | 自动通过 HID 开始、逐包确认 CDC 上传并结束校验 | `2010/01` + CDC 原始字节 + `2010/02` |
| `help` | 显示帮助 | 不发送 |
| `quit` / `exit` | 退出 | 不发送 |

地址支持 `0123456789AB`、`01:23:45:67:89:AB`、`01-23-45-67-89-AB`
和 `01 23 45 67 89 AB`。输入作为十六进制原始数据按顺序发送，不转为 ASCII，
不反转字节，也不自动附加 BLE 地址类型。地址的线上编码仍待明确，因此暂不限定为
六字节或七字节，仅检查原始数据为 1..58 字节。请勿直接假定与 NimBLE 结构体一致。

## 接收及复用接口

AP 不再开机启动；BLE 特征发现成功后触发 AP 启动事件，先停旧 AP，再按当前配置启动。
默认使用设备开机生成的 8 位 SSID 和 8 位密码，字符范围为可见 ASCII `!`～`~`。
若使用自定义配置，先执行 `ble_wifi my_ap Abc12!@#`、`ble_ap_default 1`，再连接 BLE 设备。
含空格时可用 `ble_wifi "my ap" "Abc12 34"`；空密码用 `ble_wifi my_ap ""`。
两项参数先全部校验，再按 SSID、密码顺序发送；# 和反斜杠按原始字符保留。
旧 `ble_ssid`、`ble_pass` 命令已移除。模式实际切换、有效 SSID 更新或自定义模式下的密码更新会投递 AP 重启事件。自动模式仍保存密码但不因密码更新重启；重复设置同一模式不重启。AP 启停由事件线程执行，未定义配置确认回复。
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

## 公共 OTA 控制

HID 开始和结束业务已接入：开始成功回复 AA 55 20 10 01 00，完成回复 AA 55 20 10 05 00，
失败回复 AA 55 20 10 04 00，均为空数据。以下为主机上传用法；仍需硬件联调验证。

~~~text
ota_write COM5 receive\build\blecent.bin
ota_write COM12 "D:\firmware dir\接收端.bin"
~~~

串口号选择同一设备的 CDC 串口，文件选择应用 bin。包含空格的路径可加双引号，Windows 反斜杠原样保留。
首次使用安装 host_pc/requirements.txt 中的 hidapi 和 pyserial。

工具打开文件和串口、排空旧 HID 报告后发送开始指令，等待 READY。
此后每轮一次发送最多 64 字节，只有收到 AA 55 20 10 03 01 00 才继续。
收到 AA 55 20 10 03 01 01 时，原样重发当前包，不读取下一段或增加进度。
末包不补零，也必须收到 00 确认后才发送固件总长度及结束指令；串口短写或异常直接停止。
收到 SUCCESS 且累计长度等于固件大小才显示成功；设备下次重启运行新固件，不自动重启。

2010/03 逐包回复仅 1 字节：00 成功并继续，01 重发本包。
收到 AA 55 20 10 04 00 表示设备主动上报 OTA 失败，立即停止上传，不重发。
设备 CDC 接收连续 500 次 20 ms 等待无数据（约 10 秒）会中断 OTA 并尝试上报失败。
准备完成使用 2010/01 空数据回复，最终完成使用 2010/05 空数据回复；开始和结束命令不变。
Python 仍兼容旧版 2010/03 五字节会话状态解析。
“已确认”表示 OTA 接收线程已将数据推入长度 30 的写入队列；入口 CDC 接收队列长度为 1。
USB 回调只负责分流，普通 CDC 收发仍由 UDP 初始化启动，OTA 两个线程独立运行。
最终写入、长度和镜像校验结果以 SUCCESS 为准。

HID 和 CDC 读写均在主线程，上传期间其他交互命令排队。
串口为 115200、8N1，关闭软件/硬件流控；串口写入超时为 5 秒，每轮 HID 确认等待最多 45 秒。
没有确认就不发送下一包，只有明确收到 01 才重发当前包，超时或异常直接退出。设备接收空闲约 10 秒会中断 OTA 并尝试上报 2010/04，
不依赖旧实现的 30 秒空闲超时。

手动调试保留 ota_start 和 ota_finish <固件总字节数>：
开始后必须等待 READY；每包确认收齐后才能继续，最后一包确认后才能结束。

## 设备选择与验证

```powershell
python host_pc/hid_sender.py --list
python host_pc/hid_sender.py --vid 0x303A --pid 0x4005 --serial receiver-test
python -m unittest discover -s host_pc -p "test_*.py" -v
```

多个接收端使用相同测试序列号时，请只连接一个。安装的是 `hidapi` 包，代码导入名是
`hid`，不要安装另一个名为 `hid` 的包。测试使用模拟设备，不需要安装 hidapi 或插入 USB。
协议完整记录见 `docs/usb_hid_protocol.md`。
