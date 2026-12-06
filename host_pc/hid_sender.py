"""接收端自定义 HID 命令行工具：按需发送命令，持续接收设备上报。"""

import argparse
import queue
import re
import sys
import threading

HID_REPORT_SIZE = 64  # 无 Report ID 的报告大小；HIDAPI 写入时另加一个零 ID。
HID_HEADER = b"\xaa\x55"
HID_HEADER_SIZE = 6  # 帧头 2 + 大端主功能码 2 + 子功能码 1 + 数据长度 1。
HID_MAX_DATA_SIZE = HID_REPORT_SIZE - HID_HEADER_SIZE

# 主功能码：BLE 扫描、连接及结果上报，与 receiver_usb.h 保持一致。
HID_FUNC_BLE = 0x2001
HID_SUB_BLE_SCAN = 0x01  # PC 请求扫描；设备回复单字节扫描状态。
HID_SUB_BLE_DEVICE_FOUND = 0x02  # 设备向 PC 上报发现设备的 addr。
HID_SUB_BLE_CONNECT = 0x02  # PC 下发待连接地址；按通讯方向与设备上报区分。
HID_SUB_BLE_CONNECT_RESULT = 0x03  # 设备回复单字节连接状态，见 HID_CONNECT_*。

# 连接状态与固件 receiver_usb.h 对齐，避免在解析分支中使用裸数值。
HID_CONNECT_SUCCESS = 0x00  # 全部目标特征发现成功。
HID_CONNECT_FAILED = 0x01  # 连接请求失败。
HID_CONNECT_MISMATCH = 0x02  # 设备不匹配，将主动断开。
HID_CONNECT_DISCONNECTED = 0x03  # 连接已断开。

# 主功能码：主机配置 AP 参数，设备上报 AP 状态；相同子功能码通过方向区分。
HID_FUNC_WIFI = 0x2002
HID_SUB_WIFI_AP_DEFAULT = 0x01  # PC→设备：00 自动凭据，01 自定义凭据。
HID_SUB_WIFI_SET_SSID = 0x02  # PC→设备：SSID 的 UTF-8 字节，1..32 字节。
HID_SUB_WIFI_SET_PASS = 0x03  # PC→设备：空密码或 8..58 字节，不包含结尾 NUL。
HID_SUB_WIFI_AP_STARTED = 0x01  # AP 启动成功，无数据内容。
HID_SUB_WIFI_DEVICE_CONNECTED = 0x02  # 新设备接入 Wi-Fi，数据为 MAC 地址。
HID_AP_AUTO_CREDENTIALS = 0x00  # 使用设备开机生成的 8 位 SSID 和密码。
HID_AP_CUSTOM_CREDENTIALS = 0x01  # 使用 ble_ssid / ble_pass 设置的值。

HELP = """命令：
  ble_scan                              启动一次蓝牙扫描
  ble_connect TT:AA:BB:CC:DD:EE:FF      按输入顺序发送原始十六进制地址字节
              TTAABBCCDDEEFF            TT表示地址类型(公开/隐藏)
              TT AA BB CC DD EE FF
  ble_ap_default 0/1                     0 自动凭据；1 自定义凭据，下次 AP 事件生效
  ble_ssid xxxx                          设置 SSID（UTF-8，1..32 字节）
  ble_pass xxxx                          设置密码（8..58 字节）；不带参数设置为空
  help                                  显示帮助
  quit / exit                           退出
"""


def build_report(function_code, sub_function_code, data=b""):
    """构造固定 64 字节报告，并添加 HIDAPI 要求的零 Report ID。"""
    if not 0 <= function_code <= 0xFFFF or not 0 <= sub_function_code <= 0xFF:
        raise ValueError("主功能码须为 uint16，子功能码须为 uint8")
    data = bytes(data)
    if len(data) > HID_MAX_DATA_SIZE:
        raise ValueError(f"单帧数据不能超过 {HID_MAX_DATA_SIZE} 字节")
    frame = (HID_HEADER + function_code.to_bytes(2, "big")
             + bytes((sub_function_code, len(data))) + data)
    return b"\x00" + frame.ljust(HID_REPORT_SIZE, b"\x00")


def send_hid(device, function_code, sub_function_code, data=b""):
    """复用发送入口；写入成功只代表已提交，不代表设备业务处理成功。"""
    report = build_report(function_code, sub_function_code, data)
    written = device.write(report)
    if written != len(report):
        raise OSError(f"HID 写入不完整：{written}/{len(report)} 字节")
    # report[0] 是 HIDAPI Report ID；协议中的长度字段位于 report[6]。
    frame = report[1:1 + HID_HEADER_SIZE + report[6]]
    print(f"TX: {frame.hex(' ')}", flush=True)
    return written


def parse_report(report):
    """解析无 Report ID 的 Input 报告；按长度截取数据，忽略尾部填充。"""
    report = bytes(report)
    if not HID_HEADER_SIZE <= len(report) <= HID_REPORT_SIZE or report[:2] != HID_HEADER:
        raise ValueError("HID 帧头或报告长度无效")
    data_length = report[5]
    if data_length > len(report) - HID_HEADER_SIZE:
        raise ValueError("HID 数据长度超过实际收到的字节数")
    return (int.from_bytes(report[2:4], "big"), report[4],
            report[HID_HEADER_SIZE:HID_HEADER_SIZE + data_length])


def handle_received_report(report):
    """先按主功能码、再按子功能码分支；各命令的处理集中在这里。"""
    function_code, sub_function_code, data = parse_report(report)
    prefix = f"RX [{function_code:04X}/{sub_function_code:02X}]"
    if function_code == HID_FUNC_BLE:
        if sub_function_code == HID_SUB_BLE_SCAN:
            if len(data) == 1:
                statuses = {0: "扫描启动成功", 1: "扫描完成", 2: "重复启动，当前正在扫描", 3: "扫描启动失败"}
                message = statuses.get(data[0], f"未知扫描状态：0x{data[0]:02X}")
            else:
                message = f"扫描回复无效，期望 1 字节状态：{data.hex(' ')}"
        elif sub_function_code == HID_SUB_BLE_DEVICE_FOUND:
            # 02 在接收方向只表示发现设备，不能再按连接结果解释。
            message = (f"扫描设备数据（addr 原始字节）：{data.hex(' ')}"
                       if data else "扫描设备上报无效：缺少 addr 数据")
        elif sub_function_code == HID_SUB_BLE_CONNECT_RESULT:
            if len(data) == 1:
                statuses = {
                    HID_CONNECT_SUCCESS: "蓝牙连接成功",
                    HID_CONNECT_FAILED: "蓝牙连接失败",
                    HID_CONNECT_MISMATCH: "连接到的设备不匹配，将断开连接",
                    HID_CONNECT_DISCONNECTED: "蓝牙连接断开",
                }
                message = statuses.get(data[0], f"未知连接状态：0x{data[0]:02X}")
            else:
                message = f"连接回复无效，期望 1 字节状态：{data.hex(' ')}"
        else:
            message = f"未知蓝牙子功能：{data.hex(' ')}"
    elif function_code == HID_FUNC_WIFI:
        if sub_function_code == HID_SUB_WIFI_AP_STARTED:
            message = "AP 启动成功" if not data else f"AP 启动回复无效，期望空数据：{data.hex(' ')}"
        elif sub_function_code == HID_SUB_WIFI_DEVICE_CONNECTED:
            message = (f"Wi-Fi 设备接入，MAC 原始字节：{data.hex(' ')}"
                       if data else "Wi-Fi 接入上报无效：缺少 MAC 数据")
        else:
            message = f"未知 Wi-Fi 子功能：{data.hex(' ')}"
    else:
        message = f"未知主功能：{data.hex(' ')}"
    print(f"{prefix} {message}", flush=True)


def parse_address(text):
    """把十六进制 addr 转为原始字节；不改变顺序，不附加 BLE 地址类型。"""
    text = text.strip()
    pattern = r"(?:[0-9a-fA-F]{2})+|[0-9a-fA-F]{2}(?P<sep>[:\- ])[0-9a-fA-F]{2}(?:(?P=sep)[0-9a-fA-F]{2})*"
    if not re.fullmatch(pattern, text):
        raise ValueError("addr 请使用连续十六进制，或以冒号、短横线、单个空格分隔的字节")
    address = bytes.fromhex(re.sub(r"[:\- ]", "", text))
    if not 1 <= len(address) <= HID_MAX_DATA_SIZE:
        raise ValueError(f"addr 原始数据须为 1..{HID_MAX_DATA_SIZE} 字节")
    return address


def execute_command(device, line):
    """命令校验参数及选择功能码，统一复用 send_hid；返回 False 退出。"""
    parts = line.strip().split(maxsplit=1)
    if not parts:
        return True
    command = parts[0].lower()
    argument = parts[1] if len(parts) > 1 else ""
    if command == "ble_scan":
        if argument:
            raise ValueError("用法：ble_scan")
        send_hid(device, HID_FUNC_BLE, HID_SUB_BLE_SCAN)
    elif command == "ble_connect":
        send_hid(device, HID_FUNC_BLE, HID_SUB_BLE_CONNECT, parse_address(argument))
    elif command == "ble_ap_default":
        modes = {"0": HID_AP_AUTO_CREDENTIALS, "1": HID_AP_CUSTOM_CREDENTIALS}
        if argument not in modes:
            raise ValueError("用法：ble_ap_default 0/1")
        send_hid(device, HID_FUNC_WIFI, HID_SUB_WIFI_AP_DEFAULT, bytes((modes[argument],)))
    elif command in ("ble_ssid", "ble_pass"):
        # Wi-Fi 和 HID 均按字节计长，不能按 Python 字符数校验；拒绝嵌入 NUL。
        data = argument.encode("utf-8")
        if b"\x00" in data:
            raise ValueError("SSID/密码不能包含 NUL")
        if command == "ble_ssid":
            if not 1 <= len(data) <= 32:
                raise ValueError("SSID 必须为 1..32 个 UTF-8 字节")
            sub_function = HID_SUB_WIFI_SET_SSID
        else:
            if data and not 8 <= len(data) <= HID_MAX_DATA_SIZE:
                raise ValueError("密码须为空或 8..58 个 UTF-8 字节（单帧限制）")
            sub_function = HID_SUB_WIFI_SET_PASS
        send_hid(device, HID_FUNC_WIFI, sub_function, data)
    elif command == "help" and not argument:
        print(HELP, flush=True)
    elif command in ("quit", "exit") and not argument:
        return False
    else:
        raise ValueError("未知命令或多余参数，输入 help 查看帮助")
    return True


def read_commands(commands):
    """输入可能长时间阻塞，放在后台；所有 HID 读写统一留在主线程。"""
    try:
        while True:
            commands.put(input("hid> "))
    except EOFError:
        commands.put(None)


def run_session(device):
    print(HELP, flush=True)
    commands = queue.Queue()
    # daemon 输入线程让断线、Ctrl+C 时无需等到 input 返回即可结束进程。
    threading.Thread(target=read_commands, args=(commands,), daemon=True).start()
    while True:
        try:
            line = commands.get_nowait()
        except queue.Empty:
            pass
        else:
            if line is None:
                return
            try:
                if not execute_command(device, line):
                    return
            except ValueError as error:
                print(f"命令错误：{error}", flush=True)
        # 有界读取兼顾异步上报和输入响应；超时空列表不代表断线。
        report = device.read(HID_REPORT_SIZE, 100)
        if report:
            try:
                handle_received_report(report)
            except ValueError as error:
                print(f"丢弃无效报告：{error}；原始字节：{bytes(report).hex(' ')}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vid", type=lambda x: int(x, 0), default=0x303A)
    parser.add_argument("--pid", type=lambda x: int(x, 0), default=0x4005)
    parser.add_argument("--serial", help="按序列号选择设备")
    parser.add_argument("--list", action="store_true", help="列出匹配的 HID 设备后退出")
    args = parser.parse_args()
    try:
        import hid
    except ImportError:
        print("缺少 hidapi，请运行：python -m pip install -r host_pc/requirements.txt", file=sys.stderr)
        return 1

    device = None
    try:
        devices = [item for item in hid.enumerate(args.vid, args.pid)
                   if item.get("usage_page") == 0xFF00 and item.get("usage") == 1
                   and (args.serial is None or item.get("serial_number") == args.serial)]
        for item in devices:
            print(f"{item.get('product_string')} serial={item.get('serial_number')} path={item['path']!r}")
        if args.list:
            return 0
        if not devices:
            raise RuntimeError("未找到接收端 HID，请检查原生 USB 连接及固件")
        if len(devices) != 1:
            raise RuntimeError("找到多个接收端，请只连接一个或使用 --serial 选择")
        device = hid.device()
        device.open_path(devices[0]["path"])
        run_session(device)
        return 0
    except KeyboardInterrupt:
        print("\n已停止。")
        return 0
    except (OSError, RuntimeError, ValueError) as error:
        print(f"错误：{error}", file=sys.stderr)
        return 1
    finally:
        if device is not None:
            device.close()


if __name__ == "__main__":
    sys.exit(main())
