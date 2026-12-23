"""双串口透传测试：序号/CRC 校验、接收延时及丢包统计（Python 3.10+）。"""

import argparse
import math
import random
import secrets
import struct
import threading
import time
import zlib
from contextlib import ExitStack


# 仅用于 PC 透传测试，不属于设备 HID/BLE 协议；设备原样转发即可。
# 每阶段独立标记 12 字节 + 大端序号 4 字节 + 大端负载长度 2 字节 + 负载 + CRC32 4 字节。
HEADER = struct.Struct("!12sIH")
CRC = struct.Struct("!I")
MAX_PAYLOAD = 4096


def payload_for(sequence, size):
    # 固定种子的二进制模式覆盖 00/换行/高位字节；序号不同，内容也不同。
    return random.Random(sequence).randbytes(size)


def build_frame(marker, sequence, size):
    content = HEADER.pack(marker, sequence, size) + payload_for(sequence, size)
    return content + CRC.pack(zlib.crc32(content))


class FrameParser:
    """按字节流重同步；一次 read 不代表一帧，损坏后继续寻找本阶段标记。"""

    def __init__(self, marker, size):
        self.marker = marker
        self.size = size
        self.buffer = bytearray()
        self.raw_bytes = 0
        self.bad_crc = 0
        self.bad_length = 0
        self.discarded = 0

    def feed(self, data):
        self.raw_bytes += len(data)
        self.buffer.extend(data)
        frames = []
        while True:
            position = self.buffer.find(self.marker)
            if position < 0:
                # 保留可能被本次 read 截断的标记前缀，且限制噪声下的内存占用。
                drop = max(0, len(self.buffer) - len(self.marker) + 1)
                self.discarded += drop
                del self.buffer[:drop]
                break
            if position:
                self.discarded += position
                del self.buffer[:position]
            if len(self.buffer) < HEADER.size:
                break
            _, sequence, size = HEADER.unpack_from(self.buffer)
            if size != self.size:
                self.bad_length += 1
                self.discarded += 1
                del self.buffer[:1]
                continue
            total = HEADER.size + size + CRC.size
            if len(self.buffer) < total:
                break
            content = self.buffer[:total - CRC.size]
            expected_crc = CRC.unpack_from(self.buffer, total - CRC.size)[0]
            if zlib.crc32(content) != expected_crc:
                self.bad_crc += 1
                self.discarded += 1
                del self.buffer[:1]
                continue
            frames.append((sequence, bytes(self.buffer[HEADER.size:total - CRC.size])))
            del self.buffer[:total]
        return frames


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


def run_direction(source, destination, args):
    # 两个方向依次执行；清掉上一阶段残留，不清输出队列，也不重发测试数据。
    source.reset_input_buffer()
    destination.reset_input_buffer()
    parser = FrameParser(secrets.token_bytes(12), args.size)
    lock = threading.Lock()
    stop = threading.Event()
    sent_at = {}
    received = set()
    latencies = []
    errors = []
    duplicates = unexpected = reordered = 0
    highest_sequence = -1
    written_bytes = 0
    completed_writes = 0
    interrupted = False

    def receive():
        nonlocal duplicates, unexpected, reordered, highest_sequence
        try:
            while not stop.is_set():
                data = destination.read(min(max(destination.in_waiting, 1), 8192))
                if not data:
                    continue
                arrived = time.perf_counter()
                for sequence, payload in parser.feed(data):
                    with lock:
                        if sequence not in sent_at or payload != payload_for(sequence, args.size):
                            unexpected += 1
                        elif sequence in received:
                            duplicates += 1
                        else:
                            if sequence < highest_sequence:
                                reordered += 1
                            highest_sequence = max(highest_sequence, sequence)
                            received.add(sequence)
                            latencies.append((arrived - sent_at[sequence]) * 1000)
        except Exception as exc:
            with lock:
                errors.append(f"接收失败：{exc}")
            stop.set()

    print(f"\n{source.port} → {destination.port}：{args.count} 帧，"
          f"每帧负载 {args.size} 字节（线上 {HEADER.size + args.size + CRC.size} 字节）", flush=True)
    reader = threading.Thread(target=receive, name="serial-test-reader")
    started = time.perf_counter()
    reader.start()
    try:
        next_progress = started + 0.2
        for sequence in range(args.count):
            if stop.is_set():
                break
            frame = build_frame(parser.marker, sequence, args.size)
            with lock:
                # 先发布时间，避免数据很快到达时接收线程找不到对应发送记录。
                sent_at[sequence] = time.perf_counter()
            offset = 0
            while offset < len(frame):
                count = source.write(frame[offset:])
                if not count:
                    raise OSError("串口 write 返回 0，停止测试")
                offset += count
                written_bytes += count
            completed_writes += 1
            if time.perf_counter() >= next_progress:
                with lock:
                    valid_count = len(received)
                print(f"\r已发送 {completed_writes}/{args.count} 帧，已校验 {valid_count} 帧", end="", flush=True)
                next_progress = time.perf_counter() + 0.2
            if args.interval:
                stop.wait(args.interval / 1000)
        # write 完成只代表交给驱动；继续接收，给串口排空和无线转发留出时间。
        deadline = time.perf_counter() + args.timeout
        while not stop.is_set() and time.perf_counter() < deadline:
            with lock:
                if len(received) == len(sent_at):
                    break
            stop.wait(0.01)
    except KeyboardInterrupt:
        interrupted = True
    except Exception as exc:
        errors.append(f"发送失败：{exc}")
    finally:
        stop.set()
        reader.join()  # read 超时固定 50 ms；退出前回收线程，再由调用者关闭串口。

    elapsed = time.perf_counter() - started
    missing = sorted(set(sent_at) - received)
    print(f"\r发送完整帧 {completed_writes}，有效接收 {len(received)}，"
          f"未通过校验/未到达 {len(missing)} 帧"
          f"（{len(missing) / max(len(sent_at), 1):.2%}）                  ")
    print(f"负载已校验 {len(received) * args.size} 字节；"
          f"原始线上写入 {written_bytes} / 读到 {parser.raw_bytes} 字节；"
          f"净字节缺口 {max(0, written_bytes - parser.raw_bytes)}")
    print(f"CRC 错误候选 {parser.bad_crc}，长度错误候选 {parser.bad_length}，"
          f"重复帧 {duplicates}，乱序帧 {reordered}，异常帧 {unexpected}；"
          f"跳过/残留字节 {parser.discarded + len(parser.buffer)}")
    if missing:
        print("缺失或损坏帧序号（从 0 开始，最多 20 个）：" + ", ".join(map(str, missing[:20])))
    if latencies:
        print(f"单向整帧延时 ms：min={min(latencies):.2f}，"
              f"avg={sum(latencies) / len(latencies):.2f}，"
              f"P50={percentile(latencies, .50):.2f}，P95={percentile(latencies, .95):.2f}，"
              f"max={max(latencies):.2f}")
    else:
        print("没有完整有效帧，无法统计延时。")
    print(f"本阶段耗时 {elapsed:.2f} s，有效负载吞吐 {len(received) * args.size / max(elapsed, .001):.1f} B/s")
    for error in errors:
        print(error)
    if interrupted:
        raise KeyboardInterrupt
    return not (missing or errors or duplicates or unexpected or reordered or
                parser.bad_crc or parser.bad_length or parser.discarded or parser.buffer or
                completed_writes != args.count)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    parser.add_argument("port_a", help="串口 A，例如接收端 CDC COM10")
    parser.add_argument("port_b", help="串口 B，例如发送端 USB-TTL COM15")
    parser.add_argument("--baud", type=int, default=115200, help="两个串口的波特率")
    parser.add_argument("--direction", choices=("both", "a-to-b", "b-to-a"), default="both", help="both 为依次双向测试")
    parser.add_argument("--count", type=int, default=100, help="每方向发送帧数")
    parser.add_argument("--size", type=int, default=256, help="每帧二进制负载字节数，1..4096")
    parser.add_argument("--interval", type=float, default=30, help="每帧 write 后等待时间，毫秒；0 为连续发送")
    parser.add_argument("--timeout", type=float, default=3, help="发完后继续等待接收的秒数")
    parser.add_argument("--write-timeout", type=float, default=5, help="单次串口 write 超时秒数")
    parser.add_argument("--data-bits", type=int, choices=(8,), default=8, help="二进制校验要求 8 数据位")
    parser.add_argument("--parity", choices=("N", "E", "O"), default="N")
    parser.add_argument("--stop-bits", type=float, choices=(1, 1.5, 2), default=1)
    parser.add_argument("--settle", type=float, default=1, help="打开串口后等待设备参数同步的秒数")
    args = parser.parse_args(argv)
    if args.port_a.casefold() == args.port_b.casefold():
        parser.error("需要两个不同的串口")
    if not 1 <= args.count <= 1000000 or not 1 <= args.size <= MAX_PAYLOAD or args.baud <= 0:
        parser.error("count 必须为 1..1000000，size 必须为 1..4096，baud 必须大于 0")
    if any(not math.isfinite(v) for v in (args.interval, args.timeout, args.write_timeout, args.settle)):
        parser.error("时间参数必须是有限数值")
    if args.interval < 0 or args.timeout <= 0 or args.write_timeout <= 0 or args.settle < 0:
        parser.error("interval/settle 不能小于 0，timeout/write-timeout 必须大于 0")
    try:
        import serial
    except ImportError:
        parser.exit(2, "缺少 pyserial，请运行：python -m pip install pyserial\n")
    try:
        with ExitStack() as stack:
            options = dict(baudrate=args.baud, bytesize=args.data_bits, parity=args.parity,
                           stopbits=args.stop_bits, timeout=.05, write_timeout=args.write_timeout,
                           xonxoff=False, rtscts=False, dsrdtr=False)
            # CDC 转发依赖 DTR；pyserial 打开时默认置位，不能以关闭 DTR 避免复位。
            a = stack.enter_context(serial.Serial(args.port_a, **options))
            b = stack.enter_context(serial.Serial(args.port_b, **options))
            print(f"已打开 {args.port_a} / {args.port_b}，{args.baud}，8{args.parity}{args.stop_bits:g}，DTR=1")
            print("延时包含主机驱动排队、串行发送、无线转发和接收调度；净字节缺口不能区分丢失与重复抵消。")
            time.sleep(args.settle)
            results = []
            if args.direction in ("both", "a-to-b"):
                results.append(run_direction(a, b, args))
            if args.direction in ("both", "b-to-a"):
                results.append(run_direction(b, a, args))
            print("\n测试通过：所有数据完整且顺序正确。" if all(results) else "\n测试未通过：存在缺失、损坏或其他异常，请查看各方向统计。")
            return 0 if all(results) else 1
    except KeyboardInterrupt:
        print("\n测试已中止，串口已关闭。")
        return 130
    except (serial.SerialException, OSError) as exc:
        print(f"串口操作失败：{exc}；请检查串口号并关闭占用它的串口工具。")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
