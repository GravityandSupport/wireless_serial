"""接收端自定义 HID 命令行工具：按需发送命令，持续接收设备上报。"""

import argparse
import os
import queue
import re
import sys
import threading
import time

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

# OTA：HID 控制会话，CDC 发送固件；收到额度前不能发送，不能把 READY 当无限放行。
HID_FUNC_OTA = 0x2010  # PC→设备控制 OTA；设备→PC 上报状态与额度。
HID_SUB_OTA_START = 0x01  # PC→设备：无数据，异步准备 OTA 分区。
HID_SUB_OTA_FINISH = 0x02  # PC→设备：4 字节大端固件总长度。
HID_SUB_OTA_STATUS = 0x03  # 设备→PC：状态 1 字节 + 新增额度 2 字节大端。
OTA_BUFFER_SIZE = 4096  # 与 receiver_ota.h 对齐，每次 READY 最多授权这么多 CDC 字节。
OTA_READY = 0x00  # 设备→PC：后两字节为新增 CDC 额度。
OTA_PAUSED = 0x01  # 设备→PC：正在写入，不授予额度。
OTA_SUCCESS = 0x02  # 设备→PC：已校验并设置启动分区。
OTA_FAILED = 0x03  # 设备→PC：本轮失败，必须从头开始。
OTA_BUSY = 0x04  # 设备→PC：已有会话，拒绝本次开始。
OTA_STATUS_TIMEOUT = 45.0  # 给首次擦除及设备 30 秒超时/回复留出余量，其他上报不续期。
OTA_SERIAL_WRITE_TIMEOUT = 5.0  # 一次串口写入有界；异常后不重发，避免重复写入未知前缀。
OTA_DRAIN_TIMEOUT_MS = 1  # Python hidapi 的 read(..., 0) 无超时；清空旧报告必须传正数。

HELP = """命令：
  ble_scan                              启动一次蓝牙扫描
  ble_connect TT:AA:BB:CC:DD:EE:FF      按输入顺序发送原始十六进制地址字节
              TTAABBCCDDEEFF            TT表示地址类型(公开/隐藏)
              TT AA BB CC DD EE FF
  ble_ap_default 0/1                     0 自动凭据；1 自定义凭据，下次 AP 事件生效
  ble_ssid xxxx                          设置 SSID（UTF-8，1..32 字节）
  ble_pass xxxx                          设置密码（8..58 字节）；不带参数设置为空
  ota_start                             开始 OTA，等待设备 READY 后按额度发送 CDC
  ota_finish <固件字节数>                 CDC 文件发送完后提交总长度，设备校验成功后重启
  ota_write <串口号> <xxx.bin>            自动开始、按额度发送固件并结束校验，路径可加双引号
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
    elif function_code == HID_FUNC_OTA and sub_function_code == HID_SUB_OTA_STATUS:
        if len(data) == 3:
            statuses = {OTA_READY: "允许发送", OTA_PAUSED: "暂停，正在写入",
                        OTA_SUCCESS: "OTA 成功，下次重启生效",
                        OTA_FAILED: "OTA 失败，需从头开始", OTA_BUSY: "拒绝重复开始，原会话继续"}
            message = (f"{statuses.get(data[0], '未知 OTA 状态')}；"
                       f"新增 CDC 额度={int.from_bytes(data[1:], 'big')} 字节")
        else:
            message = f"OTA 状态无效，期望 3 字节：{data.hex(' ')}"
    else:
        message = f"未知主功能：{data.hex(' ')}"
    # 仅隐藏合法 OTA 状态，不能把 BLE 地址类型 0/1 当作 OTA 状态过滤。
    if not (function_code == HID_FUNC_OTA and sub_function_code == HID_SUB_OTA_STATUS
            and len(data) == 3 and data[0] in (OTA_READY, OTA_PAUSED, OTA_SUCCESS)):
        print(f"{prefix} {message}", flush=True)
    return function_code, sub_function_code, data


def wait_ota_status(device, deadline=None):
    """主线程继续读取 HID；非 OTA 上报正常显示，但不能拿它当作发送额度。"""
    if deadline is None:
        deadline = time.monotonic() + OTA_STATUS_TIMEOUT
    while time.monotonic() < deadline:
        report = device.read(HID_REPORT_SIZE, 100)
        if not report:
            continue
        function, sub, data = handle_received_report(report)
        if function != HID_FUNC_OTA or sub != HID_SUB_OTA_STATUS:
            continue
        if len(data) != 3:
            raise RuntimeError("OTA 状态长度无效，停止上传")
        status, credit = data[0], int.from_bytes(data[1:], "big")
        if status == OTA_READY:
            if not 1 <= credit <= OTA_BUFFER_SIZE:
                raise RuntimeError(f"设备 OTA 额度无效：{credit}")
        elif status not in (OTA_PAUSED, OTA_SUCCESS, OTA_FAILED, OTA_BUSY) or credit != 0:
            raise RuntimeError("OTA 状态或额度无效，停止上传")
        if status in (OTA_FAILED, OTA_BUSY):
            raise RuntimeError("设备 OTA 失败或忙，停止上传；等待原会话清理后重新开始")
        if status != OTA_PAUSED:
            return status, credit
    raise TimeoutError("等待 OTA 状态超时，停止上传；等待设备清理后重新开始")


def ota_write(device, port, image_path):
    """自动上传应用 bin，HID 和 CDC 都由主线程操作，其他命令排队到上传结束。"""
    with open(image_path, "rb") as image:
        image_size = os.fstat(image.fileno()).st_size
        if not 1 <= image_size <= 0xFFFFFFFF:
            raise ValueError("OTA 固件大小必须为 1..4294967295 字节")
        try:
            import serial
        except ImportError as error:
            raise RuntimeError("缺少 pyserial，请运行：python -m pip install -r host_pc/requirements.txt") from error

        # 先成功打开文件及串口再开始 OTA，避免本地错误让设备进入无数据等待。
        # CDC 额度由 HID 控制，不启用串口软件/硬件流控，也不使用可能无限等待的 flush。
        print(f"OTA：正在打开 CDC 串口 {port}...", flush=True)
        with serial.Serial(port=port, baudrate=115200, timeout=0,
                           write_timeout=OTA_SERIAL_WRITE_TIMEOUT,
                           xonxoff=False, rtscts=False, dsrdtr=False) as cdc:
            # 清理开始前已排队的旧回复，防止把旧 READY 当成本次额度。
            # 有界排空，持续上报时拒绝开始；此时尚未发 START，不会丢弃本次回复。
            # 注意此 Python 绑定的 timeout_ms=0 会调用阻塞 hid_read，并非底层
            # hid_read_timeout(..., 0) 的非阻塞语义；否则 PC 等回复、设备等 START。
            print("OTA：CDC 已打开，正在清理旧 HID 回复...", flush=True)
            for _ in range(256):
                stale = device.read(HID_REPORT_SIZE, OTA_DRAIN_TIMEOUT_MS)
                if not stale:
                    break
                handle_received_report(stale)
            else:
                raise RuntimeError("HID 待收报告过多，请稍后重试 OTA")
            print(f"OTA 开始：{image_path}，{image_size} 字节，CDC={port}", flush=True)
            send_hid(device, HID_FUNC_OTA, HID_SUB_OTA_START)
            print("OTA：开始命令已提交，等待设备 READY...", flush=True)
            sent = 0
            while sent < image_size:
                status, credit = wait_ota_status(device)
                if status != OTA_READY:
                    raise RuntimeError("固件尚未发送完却收到 OTA 成功状态")
                chunk_size = min(credit, image_size - sent)
                chunk = image.read(chunk_size)
                if len(chunk) != chunk_size:
                    raise OSError("上传期间固件文件变短，停止上传")
                offset = 0
                # 只续写明确未提交的后缀；超时异常可能已有未知前缀入队，不能自动重发。
                while offset < len(chunk):
                    written = cdc.write(chunk[offset:])
                    if not isinstance(written, int) or not 0 < written <= len(chunk) - offset:
                        raise OSError("CDC 写入无进展或返回长度无效，停止上传")
                    offset += written
                    sent += written
                print(f"\033[1GOTA 已提交：{sent}/{image_size} 字节（{sent * 100 // image_size}%）", flush=True, end="")

            # 不等下一次 READY，直接封口尾窗；固件允许 HID 结束先于 CDC 尾部到达。
            send_hid(device, HID_FUNC_OTA, HID_SUB_OTA_FINISH, image_size.to_bytes(4, "big"))
            deadline = time.monotonic() + OTA_STATUS_TIMEOUT
            while time.monotonic() < deadline:
                status, _ = wait_ota_status(device, deadline)
                if status == OTA_SUCCESS:
                    print("OTA 上传成功，设备即将自动重启并运行新固件。", flush=True)
                    return
                # 整窗结尾可能留下先前授予的 READY，文件已发完，不再消费该额度。
            raise TimeoutError("等待 OTA 校验结果超时")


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
    elif command == "ota_write":
        # 只分离串口号与剩余路径，保留 Windows 反斜杠及路径内的空格。
        upload_args = argument.split(maxsplit=1)
        if len(upload_args) != 2:
            raise ValueError('用法：ota_write COM5 "D:\\firmware path\\xxx.bin"')
        port, image_path = upload_args
        if image_path.startswith(('"', "'")):
            if len(image_path) < 2 or image_path[-1] != image_path[0]:
                raise ValueError("固件路径引号未闭合")
            image_path = image_path[1:-1]
        if not image_path:
            raise ValueError("固件路径不能为空")
        ota_write(device, port, image_path)
    elif command == "ota_start" and not argument:
        send_hid(device, HID_FUNC_OTA, HID_SUB_OTA_START)
    elif command == "ota_finish":
        if not argument.isdecimal() or not 1 <= int(argument) <= 0xFFFFFFFF:
            raise ValueError("用法：ota_finish <固件总字节数，1..4294967295>")
        send_hid(device, HID_FUNC_OTA, HID_SUB_OTA_FINISH, int(argument).to_bytes(4, "big"))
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
            except (OSError, RuntimeError) as error:
                print(f"命令执行失败：{error}", flush=True)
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
