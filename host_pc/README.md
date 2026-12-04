# Python HID 上位机验证

在工程根目录运行（建议 Python 3.10 或以上）：

```powershell
python -m pip install -r host_pc/requirements.txt
python host_pc/hid_sender.py
```

ESP32 烧录接收端固件后，连接原生 USB（GPIO19 D- / GPIO20 D+）。
程序匹配 VID=0x303A、PID=0x4005、Usage Page=0xFF00、Usage=1，
打开自定义 HID 接口，立即发送第一包，此后每 1 秒发送一次。Ctrl+C 停止。
断开连接或写入失败时退出，重新连接后再次运行。

每包是 `Hello ESP32 HID #序号` 的 UTF-8 数据，末尾补零到 64 字节。
HIDAPI 写入时额外添加 0x00 Report ID，总共传入 65 字节；ESP32 收到的是 64 字节有效报文。
ESP32 通过原有 UART 日志打印 `receiver_usb: HID RX: 64 bytes` 及十六进制内容。
主机显示 TX 仅代表写入成功，实际接收请以 ESP32 日志为准。

```powershell
python host_pc/hid_sender.py --list
python host_pc/hid_sender.py --message "test"
python host_pc/hid_sender.py --vid 0x303A --pid 0x4005 --serial receiver-test
```

消息加序号后的 UTF-8 长度不能超过 64 字节。多个接收端使用相同测试序列号时，请只连接一个。
安装的是 `hidapi` 包，代码导入名是 `hid`，不要安装另一个名为 `hid` 的包。

协议参考：[HIDAPI 输出报文说明](https://libusb.info/hidapi/group__API.html)。
