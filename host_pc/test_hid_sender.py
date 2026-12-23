"""无需 USB 硬件的协议测试：校验线上字节、异常报文及命令交互。"""

import contextlib
import io
import queue
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import MagicMock, Mock, patch

import hid_sender as hid


class HidProtocolTests(unittest.TestCase):
    def setUp(self):
        self.device = Mock()
        self.device.write.side_effect = len
        self.output = io.StringIO()
        self.redirect = contextlib.redirect_stdout(self.output)
        self.redirect.__enter__()
        self.addCleanup(self.redirect.__exit__, None, None, None)

    def test_scan_wire_bytes(self):
        hid.execute_command(self.device, "ble_scan")
        report = self.device.write.call_args.args[0]
        self.assertEqual(report, bytes.fromhex("00 aa 55 20 01 01 00") + bytes(58))

    def test_ota_control_wire_bytes(self):
        hid.execute_command(self.device, "ota_start")
        self.assertEqual(self.device.write.call_args.args[0],
                         bytes.fromhex("00 aa 55 20 10 01 00") + bytes(58))
        hid.execute_command(self.device, "ota_finish 66051")
        self.assertEqual(self.device.write.call_args.args[0],
                         bytes.fromhex("00 aa 55 20 10 02 04 00 01 02 03") + bytes(54))

    def test_ota_invalid_lengths_do_not_send(self):
        for argument in ("", "0", "-1", "4294967296", "12.3", "abc"):
            with self.subTest(argument=argument), self.assertRaises(ValueError):
                hid.execute_command(self.device, "ota_finish " + argument)
        self.device.write.assert_not_called()

    def test_ota_received_status(self):
        for value in (hid.OTA_RECEIVED, hid.OTA_RETRY):
            self.device.read.return_value = hid.build_report(
                hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS, bytes((value,)))[1:]
            self.assertEqual(hid.wait_ota_status(self.device), (value, None))

    def test_ota_ready_complete_wire_and_parser(self):
        cases = ((hid.HID_SUB_OTA_START, "aa 55 20 10 01 00", (hid.OTA_READY, 0)),
                 (hid.HID_SUB_OTA_COMPLETE, "aa 55 20 10 05 00", (hid.OTA_SUCCESS, None)))
        for sub, wire, expected in cases:
            with self.subTest(sub=sub):
                report = hid.build_report(hid.HID_FUNC_OTA, sub)
                self.assertEqual(report, b"\x00" + bytes.fromhex(wire).ljust(64, b"\x00"))
                self.device.read.return_value = report[1:]
                self.assertEqual(hid.wait_ota_status(self.device), expected)

    def test_ota_ready_complete_reject_payload(self):
        for sub in (hid.HID_SUB_OTA_START, hid.HID_SUB_OTA_COMPLETE):
            with self.subTest(sub=sub):
                self.device.read.return_value = hid.build_report(hid.HID_FUNC_OTA, sub, b"x")[1:]
                with self.assertRaisesRegex(RuntimeError, "数据长度无效"):
                    hid.wait_ota_status(self.device)

    def test_ota_complete_cannot_confirm_unfinished_packet(self):
        with self.assertRaises(RuntimeError):
            self.run_upload(b"x" * 128, ["ready_new", "complete_new"])
        self.last_cdc.write.assert_called_once()
        self.assertEqual(self.device.write.call_count, 2)

    def test_ota_failed_report_wire_and_parser(self):
        report = hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_FAILED)
        self.assertEqual(report, b"\x00" + bytes.fromhex("aa 55 20 10 04 00").ljust(64, b"\x00"))
        self.device.read.return_value = report[1:]
        with self.assertRaisesRegex(RuntimeError, "设备上报 OTA 失败"):
            hid.wait_ota_status(self.device)
        self.assertIn("OTA 失败", self.output.getvalue())

    def test_ota_failure_stops_each_upload_phase(self):
        cases = ((["failed"], 0, 1),
                 ([(hid.OTA_READY, 0), "failed"], 1, 2),
                 ([(hid.OTA_READY, 0), (hid.OTA_RECEIVED, None), "failed"], 1, 3))
        for statuses, cdc_calls, hid_calls in cases:
            with self.subTest(statuses=statuses):
                self.device.reset_mock()
                with self.assertRaisesRegex(RuntimeError, "设备上报 OTA 失败"):
                    self.run_upload(b"x" * 64, statuses)
                self.assertEqual(self.last_cdc.write.call_count, cdc_calls)
                self.assertEqual(self.device.write.call_count, hid_calls)

    def test_ota_malformed_failure_report_stops_upload(self):
        with self.assertRaisesRegex(RuntimeError, "失败上报数据长度无效"):
            self.run_upload(b"x" * 64, [(hid.OTA_READY, 0), "bad_failed"])
        self.last_cdc.write.assert_called_once()
        self.assertEqual(self.device.write.call_count, 2)

    def test_ota_write_command_preserves_windows_path(self):
        with patch.object(hid, "ota_write") as upload:
            hid.execute_command(self.device, 'ota_write COM12 "D:\\firmware dir\\接收端.bin"')
            upload.assert_called_once_with(self.device, "COM12", "D:\\firmware dir\\接收端.bin")
        for argument in ("", "COM5", 'COM5 "missing.bin', 'COM5 ""'):
            with self.subTest(argument=argument), patch.object(hid, "ota_write") as upload:
                with self.assertRaises(ValueError):
                    hid.execute_command(self.device, "ota_write " + argument)
                upload.assert_not_called()

    def run_upload(self, payload, statuses, write_limit=None, write_error=None):
        """设备仅在回复 00 后提交当前包，回复 01 后允许原样重发。"""
        cdc = Mock()
        serial_context = MagicMock()
        serial_context.__enter__.return_value = cdc
        serial_factory = Mock(return_value=serial_context)
        replies = iter(statuses)
        confirmed = bytearray()
        pending = b""
        may_send = False
        attempts = []
        marker_received = False

        def read_report(size, timeout):
            nonlocal pending, may_send, marker_received
            self.assertGreater(timeout, 0)
            if timeout == hid.OTA_DRAIN_TIMEOUT_MS:
                return b""
            status = next(replies)
            if status == "timeout":
                raise TimeoutError("模拟确认丢失")
            if status in ("ready_new", "complete_new"):
                sub = hid.HID_SUB_OTA_START if status == "ready_new" else hid.HID_SUB_OTA_COMPLETE
                if status == "ready_new":
                    may_send = True
                return hid.build_report(hid.HID_FUNC_OTA, sub)[1:]
            if status in ("failed", "bad_failed"):
                data = b"" if status == "failed" else b"\x00"
                return hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_FAILED, data)[1:]
            if status == "ble":
                return hid.build_report(hid.HID_FUNC_BLE, hid.HID_SUB_BLE_SCAN, b"\x01")[1:]
            code, received = status
            if received is None:
                if pending:
                    self.assertTrue(marker_received, "收到块确认前必须先发送长度封口命令")
                if code == hid.OTA_RECEIVED:
                    confirmed.extend(pending)
                    pending = b""
                    may_send = True
                elif code == hid.OTA_RETRY:
                    self.assertTrue(pending, "重发指令必须对应当前包")
                    may_send = True
                data = bytes((code,))
            else:
                if code == hid.OTA_READY:
                    may_send = True
                data = bytes((code,)) + received.to_bytes(4, "big")
            return hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS, data)[1:]

        def write_data(data):
            nonlocal pending, may_send, marker_received
            self.assertTrue(may_send, "未收到允许信号禁止发送")
            expected = payload[len(confirmed):len(confirmed) + hid.OTA_PACKET_SIZE]
            self.assertEqual(bytes(data), expected)
            if pending:
                self.assertEqual(bytes(data), pending, "01 后只能重发当前包")
            may_send = False
            attempts.append(bytes(data))
            if write_error is not None:
                raise write_error
            marker_received = False
            written = len(data) if write_limit is None else min(len(data), write_limit)
            pending = bytes(data[:written])
            return written

        def write_hid(report):
            nonlocal marker_received
            _, sub, data = hid.parse_report(report[1:])
            if sub == hid.HID_SUB_OTA_BLOCK_END:
                self.assertTrue(pending)
                self.assertEqual(len(data), 2)
                self.assertEqual(int.from_bytes(data, "big"), len(pending))
                marker_received = True
            if sub == hid.HID_SUB_OTA_FINISH:
                self.assertEqual(bytes(confirmed), payload, "所有包收到 00 后才能结束")
            return len(report)

        self.device.write.side_effect = write_hid
        self.device.read.side_effect = read_report
        cdc.write.side_effect = write_data
        self.last_cdc = cdc
        self.attempts = attempts
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "firmware.bin"
            path.write_bytes(payload)
            with patch.dict("sys.modules", {"serial": SimpleNamespace(Serial=serial_factory)}):
                try:
                    hid.ota_write(self.device, "COM12", str(path))
                finally:
                    if payload:
                        serial_context.__exit__.assert_called_once()
        return bytes(confirmed), cdc, serial_factory

    def success_statuses(self, size):
        count = (size + hid.OTA_PACKET_SIZE - 1) // hid.OTA_PACKET_SIZE
        return (["ready_new"] + [(hid.OTA_RECEIVED, None)] * count + ["complete_new"])

    def test_ota_ack_and_retry_wire_bytes(self):
        for status, frame in ((hid.OTA_RECEIVED, "aa 55 20 10 03 01 00"),
                              (hid.OTA_RETRY, "aa 55 20 10 03 01 01")):
            report = hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS, bytes((status,)))
            self.assertEqual(report, b"\x00" + bytes.fromhex(frame).ljust(64, b"\x00"))

    def test_ota_block_end_wire_bytes(self):
        for size, wire in ((2048, "aa 55 20 10 05 02 08 00"),
                           (123, "aa 55 20 10 05 02 00 7b")):
            with self.subTest(size=size):
                report = hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_BLOCK_END,
                                          size.to_bytes(2, "big"))
                self.assertEqual(report[1:], bytes.fromhex(wire).ljust(64, b"\x00"))

    def test_ota_upload_packets_and_other_reports(self):
        payload = bytes(range(256)) * 16 + b"tail\x00\xff"
        statuses = self.success_statuses(len(payload))
        statuses.insert(1, "ble")
        confirmed, _, factory = self.run_upload(payload, statuses)
        self.assertEqual(confirmed, payload)
        self.assertEqual(b"".join(self.attempts), payload)
        self.assertEqual(factory.call_args.kwargs["write_timeout"], hid.OTA_SERIAL_WRITE_TIMEOUT)
        frames = [hid.parse_report(call.args[0][1:]) for call in self.device.write.call_args_list]
        expected_blocks = [min(hid.OTA_PACKET_SIZE, len(payload) - n)
                           for n in range(0, len(payload), hid.OTA_PACKET_SIZE)]
        self.assertEqual([sub for _, sub, _ in frames],
                         [hid.HID_SUB_OTA_START] + [hid.HID_SUB_OTA_BLOCK_END] * len(expected_blocks) + [hid.HID_SUB_OTA_FINISH])
        self.assertEqual([int.from_bytes(data, "big") for _, sub, data in frames if sub == hid.HID_SUB_OTA_BLOCK_END], expected_blocks)
        self.assertEqual(frames[-1][2], len(payload).to_bytes(4, "big"))
        self.assertIn("OTA 上传成功", self.output.getvalue())
        self.assertIn("扫描完成", self.output.getvalue())

    def test_ota_upload_short_tail_and_exact_packet(self):
        for size in (1, 17, 64, 65, 128, 2047, 2048, 2049, 4096):
            with self.subTest(size=size):
                self.device.reset_mock()
                confirmed, _, _ = self.run_upload(b"x" * size, self.success_statuses(size))
                self.assertEqual(confirmed, b"x" * size)

    def test_ota_01_retries_exact_current_packet(self):
        payload = bytes(range(256)) * 8 + b"x"
        self.run_upload(payload, [
            (hid.OTA_READY, 0), (hid.OTA_RETRY, None), (hid.OTA_RETRY, None),
            (hid.OTA_RECEIVED, None), (hid.OTA_RETRY, None),
            (hid.OTA_RECEIVED, None), (hid.OTA_SUCCESS, len(payload))])
        self.assertEqual(self.attempts, [payload[:2048]] * 3 + [payload[2048:]] * 2)

    def test_ota_drain_uses_positive_timeout(self):
        self.run_upload(b"firmware", self.success_statuses(8))
        self.assertEqual(self.device.read.call_args_list[0].args,
                         (hid.HID_REPORT_SIZE, hid.OTA_DRAIN_TIMEOUT_MS))

    def test_ota_invalid_ready_sends_no_data(self):
        for status in ((hid.OTA_BUSY, 0), (hid.OTA_FAILED, 0),
                       (hid.OTA_READY, 64), (hid.OTA_RECEIVED, None), (hid.OTA_SUCCESS, 0)):
            with self.subTest(status=status):
                self.device.reset_mock()
                with self.assertRaises(RuntimeError):
                    self.run_upload(b"firmware", [status])
                self.last_cdc.write.assert_not_called()

    def test_ota_no_ack_or_invalid_ack_does_not_send_next_packet(self):
        for response, error in (("timeout", TimeoutError), ((hid.OTA_FAILED, 0), RuntimeError),
                                ((2, None), RuntimeError), ((hid.OTA_SUCCESS, 64), RuntimeError)):
            with self.subTest(response=response):
                self.device.reset_mock()
                with self.assertRaises(error):
                    self.run_upload(b"x" * 128, [(hid.OTA_READY, 0), response])
                self.last_cdc.write.assert_called_once()
                self.assertEqual(self.device.write.call_count, 2)

    def test_ota_retry_then_timeout_never_advances(self):
        with self.assertRaises(TimeoutError):
            self.run_upload(b"x" * 128, [(hid.OTA_READY, 0), (hid.OTA_RETRY, None), "timeout"])
        self.assertEqual(self.attempts, [b"x" * 128] * 2)
        self.assertEqual(self.device.write.call_count, 3)

    def test_ota_last_packet_requires_ack(self):
        with self.assertRaises(TimeoutError):
            self.run_upload(b"last", [(hid.OTA_READY, 0), "timeout"])
        self.assertEqual(self.device.write.call_count, 2)

    def test_ota_wrong_final_length_is_rejected(self):
        with self.assertRaises(RuntimeError):
            self.run_upload(b"x" * 64, [(hid.OTA_READY, 0), (hid.OTA_RECEIVED, None),
                                      (hid.OTA_SUCCESS, 63)])

    def test_ota_short_write_or_exception_does_not_retry(self):
        for limit, error in ((0, None), (3, None), (64, OSError("write timeout"))):
            with self.subTest(limit=limit, error=error):
                self.device.reset_mock()
                with self.assertRaises(OSError):
                    self.run_upload(b"firmware", [(hid.OTA_READY, 0)], limit, error)
                self.last_cdc.write.assert_called_once()
                self.assertEqual(self.device.write.call_count, 1)

    def test_ota_empty_file_does_not_start(self):
        with self.assertRaises(ValueError):
            self.run_upload(b"", [])
        self.device.write.assert_not_called()

    def test_ota_status_timeout_is_bounded_by_clock(self):
        self.device.read.return_value = []
        with patch.object(hid.time, "monotonic", side_effect=[0, 0, hid.OTA_STATUS_TIMEOUT + 1]):
            with self.assertRaises(TimeoutError):
                hid.wait_ota_status(self.device)
        self.device.read.assert_called_once()

    def test_ota_rejects_old_data_ack(self):
        self.device.read.return_value = hid.build_report(
            hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS, bytes.fromhex("01 00 00 00 40"))[1:]
        with self.assertRaises(RuntimeError):
            hid.wait_ota_status(self.device)

    def test_connect_wire_bytes_preserve_address_order(self):
        hid.execute_command(self.device, "ble_connect 01:23:45:67:89:AB")
        report = self.device.write.call_args.args[0]
        self.assertEqual(report[:13], bytes.fromhex("00 aa 55 20 01 02 06 01 23 45 67 89 ab"))
        self.assertEqual(len(report), 65)
        self.assertEqual(report[13:], bytes(52))

    def test_address_formats(self):
        for address in ("0123456789ab", "01:23:45:67:89:AB", "01-23-45-67-89-AB", "01 23 45 67 89 AB"):
            with self.subTest(address=address):
                self.assertEqual(hid.parse_address(address), bytes.fromhex("01 23 45 67 89 ab"))

    def test_ap_configuration_wire_bytes(self):
        cases = (
            ("ble_ap_default 0", ["aa 55 20 02 01 01 00"]),
            ("ble_ap_default 1", ["aa 55 20 02 01 01 01"]),
            ("ble_wifi my_ap Abc12!@#", ["aa 55 20 02 02 05 6d 79 5f 61 70",
                                           "aa 55 20 02 03 08 41 62 63 31 32 21 40 23"]),
            ('ble_wifi my_ap ""', ["aa 55 20 02 02 05 6d 79 5f 61 70", "aa 55 20 02 03 00"]),
        )
        for command, frames in cases:
            with self.subTest(command=command):
                self.device.write.reset_mock()
                hid.execute_command(self.device, command)
                self.assertEqual([call.args[0] for call in self.device.write.call_args_list],
                                 [b"\x00" + bytes.fromhex(frame).ljust(64, b"\x00") for frame in frames])

    def test_ap_configuration_counts_utf8_bytes(self):
        hid.execute_command(self.device, "ble_wifi 测试AP " + "a" * 58)
        ssid_report, pass_report = [call.args[0] for call in self.device.write.call_args_list]
        data = "测试AP".encode("utf-8")
        self.assertEqual(ssid_report[6], len(data))
        self.assertEqual(ssid_report[7:7 + len(data)], data)
        self.assertEqual(pass_report[6], 58)

    def test_wifi_quoted_spaces_and_literal_characters(self):
        hid.execute_command(self.device, r'ble_wifi "my ap" "a#b\c def"')
        frames = [hid.parse_report(call.args[0][1:]) for call in self.device.write.call_args_list]
        self.assertEqual(frames, [(hid.HID_FUNC_WIFI, hid.HID_SUB_WIFI_SET_SSID, b"my ap"),
                                 (hid.HID_FUNC_WIFI, hid.HID_SUB_WIFI_SET_PASS, b"a#b\\c def")])

    def test_invalid_ap_configuration_does_not_write(self):
        for command in ("ble_ap_default", "ble_ap_default 2", "ble_ap_default 01",
                        "ble_ssid my_ap", "ble_pass Abc12!@#", "ble_wifi", "ble_wifi ssid",
                        'ble_wifi "" 12345678', 'ble_wifi "unclosed 12345678',
                        "ble_wifi ssid 12345678 extra", "ble_wifi " + "测" * 11 + " 12345678",
                        "ble_wifi ssid short", "ble_wifi ssid " + "x" * 59,
                        "ble_wifi a\x00b 12345678", "ble_wifi ssid abcd\x00efgh"):
            with self.subTest(command=command), self.assertRaises(ValueError):
                hid.execute_command(self.device, command)
        self.device.write.assert_not_called()

    def test_invalid_commands_do_not_write(self):
        for command in ("ble_scan extra", "ble_connect", "ble_connect ABC", "ble_connect GG",
                        "ble_connect AA:BB-CC", "ble_connect " + "AA" * 59, "unknown", "quit extra"):
            with self.subTest(command=command), self.assertRaises(ValueError):
                hid.execute_command(self.device, command)
        self.device.write.assert_not_called()

    def test_no_data_lost_at_maximum_payload(self):
        data = bytes(range(58))
        report = hid.build_report(0x2001, 2, data)
        self.assertEqual(len(report), 65)
        self.assertEqual(hid.parse_report(report[1:]), (0x2001, 2, data))

    def test_reject_invalid_send_length_and_codes(self):
        for function, sub, data in ((0x10000, 1, b""), (-1, 1, b""),
                                    (0x2001, 256, b""), (0x2001, 1, bytes(59))):
            with self.subTest(function=function, sub=sub, size=len(data)), self.assertRaises(ValueError):
                hid.build_report(function, sub, data)

    def test_short_write_is_an_error(self):
        self.device.write.side_effect = None
        self.device.write.return_value = 64
        with self.assertRaises(OSError):
            hid.send_hid(self.device, hid.HID_FUNC_BLE, hid.HID_SUB_BLE_SCAN)

    def test_length_field_preserves_payload_zero_and_discards_padding(self):
        report = bytes.fromhex("aa 55 20 01 01 01 00") + bytes(57)
        self.assertEqual(hid.parse_report(report), (0x2001, 1, b"\x00"))

    def test_malformed_reports_rejected(self):
        for report in (b"", b"\xaa", bytes.fromhex("aa 55 20 01 01"),
                       bytes.fromhex("00 55 20 01 01 00"), bytes.fromhex("aa 55 20 01 01 02 00"),
                       bytes.fromhex("aa 55 20 01 01 3b") + bytes(58),
                       bytes.fromhex("aa 55 20 01 01 00") + bytes(59)):
            with self.subTest(report=report), self.assertRaises(ValueError):
                hid.parse_report(report)

    def test_reply_branches(self):
        cases = [
            ("aa 55 20 01 01 01 00", "扫描启动成功"),
            ("aa 55 20 01 01 01 01", "扫描完成"),
            ("aa 55 20 01 01 01 02", "重复启动"),
            ("aa 55 20 01 01 01 03", "扫描启动失败"),
            ("aa 55 20 01 02 07 01 01 23 45 67 89 ab", "原始字节"),
            ("aa 55 20 01 02 01 00", "扫描设备数据"),
            ("aa 55 20 01 02 00", "缺少 addr 数据"),
            ("aa 55 20 01 01 06 01 23 45 67 89 ab", "期望 1 字节状态"),
            ("aa 55 20 01 03 01 00", "蓝牙连接成功"),
            ("aa 55 20 01 03 01 01", "蓝牙连接失败"),
            ("aa 55 20 01 03 01 02", "连接到的设备不匹配，将断开连接"),
            ("aa 55 20 01 03 01 03", "蓝牙连接断开"),
            ("aa 55 20 02 01 00", "AP 启动成功"),
            ("aa 55 20 02 02 06 01 23 45 67 89 ab", "Wi-Fi 设备接入"),
            ("aa 55 20 01 ff 00", "未知蓝牙子功能"),
            ("aa 55 20 02 ff 00", "未知 Wi-Fi 子功能"),
            ("aa 55 ff ff 01 00", "未知主功能"),
        ]
        for frame, expected in cases:
            with self.subTest(frame=frame):
                self.output.seek(0)
                self.output.truncate()
                hid.handle_received_report(bytes.fromhex(frame))
                self.assertIn(expected, self.output.getvalue())

    def test_session_sends_only_commands_and_continues_after_bad_report(self):
        commands = queue.Queue()
        for line in ("ble_scan", "help", "quit"):
            commands.put(line)
        self.device.read.side_effect = [b"invalid", bytes.fromhex("aa 55 20 01 01 01 01")]
        # 控制输入队列，验证真实收发循环，不依赖后台线程调度或实体 USB。
        with patch.object(hid.queue, "Queue", return_value=commands), patch.object(hid.threading, "Thread"):
            hid.run_session(self.device)
        self.assertEqual(self.device.write.call_count, 1)
        self.assertEqual(self.device.read.call_count, 2)
        self.assertIn("丢弃无效报告", self.output.getvalue())
        self.assertIn("扫描完成", self.output.getvalue())

    def test_exit_and_eof_send_nothing(self):
        for line in ("quit", None):
            commands = queue.Queue()
            commands.put(line)
            with patch.object(hid.queue, "Queue", return_value=commands), patch.object(hid.threading, "Thread"):
                hid.run_session(self.device)
        self.device.write.assert_not_called()
        self.device.read.assert_not_called()


if __name__ == "__main__":
    unittest.main()
