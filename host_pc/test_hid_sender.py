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

    def test_ota_credit_status(self):
        report = hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS,
                                  bytes.fromhex("00 10 00"))[1:]
        hid.handle_received_report(report)
        self.assertIn("新增 CDC 额度=4096 字节", self.output.getvalue())

    def test_ota_write_command_preserves_windows_path(self):
        with patch.object(hid, "ota_write") as upload:
            hid.execute_command(self.device, 'ota_write COM12 "D:\\firmware dir\\接收端.bin"')
            upload.assert_called_once_with(self.device, "COM12", "D:\\firmware dir\\接收端.bin")
        for argument in ("", "COM5", 'COM5 "missing.bin', 'COM5 ""'):
            with self.subTest(argument=argument), patch.object(hid, "ota_write") as upload:
                with self.assertRaises(ValueError):
                    hid.execute_command(self.device, "ota_write " + argument)
                upload.assert_not_called()

    def run_upload(self, payload, statuses, write_limit=37, write_error=None):
        """真实运行上传循环；模拟设备逐窗授权，串口端断言每次写入均未超额度。"""
        cdc = Mock()
        serial_context = MagicMock()
        serial_context.__enter__.return_value = cdc
        serial_factory = Mock(return_value=serial_context)
        replies = iter(statuses)
        allowance = 0
        submitted = bytearray()

        def read_report(size, timeout):
            nonlocal allowance
            # 按实际 Python HID 绑定约束模拟，零超时会永久阻塞，不能伪装为立即返回。
            self.assertGreater(timeout, 0, "Python hidapi 零超时可能阻塞，不能用于清空旧报告")
            if timeout == hid.OTA_DRAIN_TIMEOUT_MS:
                return b""  # START 前的旧报告已排空。
            status = next(replies)
            if status == "ble":
                return hid.build_report(hid.HID_FUNC_BLE, hid.HID_SUB_BLE_SCAN, b"\x01")[1:]
            code, credit = status
            if code == hid.OTA_READY:
                allowance += credit
            return hid.build_report(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_STATUS,
                                    bytes((code,)) + credit.to_bytes(2, "big"))[1:]

        def write_data(data):
            nonlocal allowance
            self.assertLessEqual(len(data), allowance)
            if write_error is not None:
                raise write_error
            written = min(len(data), write_limit)
            submitted.extend(data[:written])
            allowance -= written
            return written

        self.device.read.side_effect = read_report
        cdc.write.side_effect = write_data
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "firmware.bin"
            path.write_bytes(payload)
            with patch.dict("sys.modules", {"serial": SimpleNamespace(Serial=serial_factory)}):
                try:
                    hid.ota_write(self.device, "COM12", str(path))
                finally:
                    # 包括异常路径都必须关闭本次打开的串口。
                    if payload:
                        serial_context.__exit__.assert_called_once()
        return bytes(submitted), cdc, serial_factory

    def test_ota_upload_windows_partial_writes_and_other_reports(self):
        payload = bytes(range(256)) * 16 + b"tail\x00\xff"
        submitted, cdc, factory = self.run_upload(payload, [
            "ble", (hid.OTA_READY, 4096), (hid.OTA_PAUSED, 0),
            (hid.OTA_READY, 4096), (hid.OTA_PAUSED, 0), (hid.OTA_SUCCESS, 0)])
        self.assertEqual(submitted, payload)
        self.assertGreater(cdc.write.call_count, 2)
        self.assertEqual(factory.call_args.kwargs["write_timeout"], hid.OTA_SERIAL_WRITE_TIMEOUT)
        frames = [hid.parse_report(call.args[0][1:]) for call in self.device.write.call_args_list]
        self.assertEqual(frames, [(hid.HID_FUNC_OTA, hid.HID_SUB_OTA_START, b""),
                                 (hid.HID_FUNC_OTA, hid.HID_SUB_OTA_FINISH,
                                  len(payload).to_bytes(4, "big"))])
        self.assertIn("OTA 上传成功", self.output.getvalue())
        self.assertIn("扫描完成", self.output.getvalue())

    def test_ota_upload_short_tail_and_exact_window(self):
        for size in (1, 17, 4096):
            with self.subTest(size=size):
                self.device.reset_mock()
                statuses = [(hid.OTA_READY, 4096)]
                if size == 4096:
                    statuses += [(hid.OTA_PAUSED, 0), (hid.OTA_READY, 4096)]
                statuses += [(hid.OTA_SUCCESS, 0)]
                submitted, _, _ = self.run_upload(b"x" * size, statuses)
                self.assertEqual(submitted, b"x" * size)

    def test_ota_drain_uses_positive_timeout_and_start_is_sent(self):
        self.run_upload(b"firmware", [(hid.OTA_READY, 4096), (hid.OTA_SUCCESS, 0)])
        self.assertEqual(self.device.read.call_args_list[0].args,
                         (hid.HID_REPORT_SIZE, hid.OTA_DRAIN_TIMEOUT_MS))
        self.assertGreater(hid.OTA_DRAIN_TIMEOUT_MS, 0)
        self.assertIn("开始命令已提交", self.output.getvalue())
        first = hid.parse_report(self.device.write.call_args_list[0].args[0][1:])
        self.assertEqual(first, (hid.HID_FUNC_OTA, hid.HID_SUB_OTA_START, b""))

    def test_ota_upload_rejection_or_invalid_credit_sends_no_data(self):
        for status in ((hid.OTA_BUSY, 0), (hid.OTA_FAILED, 0),
                       (hid.OTA_READY, 0), (hid.OTA_READY, 4097), (hid.OTA_PAUSED, 1)):
            with self.subTest(status=status):
                self.device.reset_mock()
                with self.assertRaises(RuntimeError):
                    self.run_upload(b"firmware", [status])
                self.assertEqual(self.device.write.call_count, 1)  # 只发送 START，不能提交 FINISH。

    def test_ota_upload_failure_does_not_continue_next_window(self):
        with self.assertRaises(RuntimeError):
            self.run_upload(b"x" * 5000, [(hid.OTA_READY, 4096), (hid.OTA_FAILED, 0)])
        self.assertEqual(self.device.write.call_count, 1)

    def test_ota_upload_zero_write_or_exception_does_not_retry(self):
        for limit, error in ((0, None), (37, OSError("write timeout"))):
            with self.subTest(limit=limit, error=error):
                self.device.reset_mock()
                with self.assertRaises(OSError):
                    self.run_upload(b"firmware", [(hid.OTA_READY, 4096)], limit, error)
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
            ("ble_ap_default 0", "aa 55 20 02 01 01 00"),
            ("ble_ap_default 1", "aa 55 20 02 01 01 01"),
            ("ble_ssid my_ap", "aa 55 20 02 02 05 6d 79 5f 61 70"),
            ("ble_pass Abc12!@#", "aa 55 20 02 03 08 41 62 63 31 32 21 40 23"),
            ("ble_pass", "aa 55 20 02 03 00"),
        )
        for command, frame in cases:
            with self.subTest(command=command):
                hid.execute_command(self.device, command)
                expected = bytes.fromhex(frame)
                self.assertEqual(self.device.write.call_args.args[0],
                                 b"\x00" + expected.ljust(64, b"\x00"))

    def test_ap_configuration_counts_utf8_bytes(self):
        hid.execute_command(self.device, "ble_ssid 测试AP")
        report = self.device.write.call_args.args[0]
        data = "测试AP".encode("utf-8")
        self.assertEqual(report[6], len(data))
        self.assertEqual(report[7:7 + len(data)], data)
        hid.execute_command(self.device, "ble_pass " + "a" * 58)
        self.assertEqual(self.device.write.call_args.args[0][6], 58)

    def test_invalid_ap_configuration_does_not_write(self):
        for command in ("ble_ap_default", "ble_ap_default 2", "ble_ap_default 01", "ble_ssid",
                        "ble_ssid " + "测" * 11, "ble_pass short", "ble_pass " + "x" * 59,
                        "ble_ssid a\x00b", "ble_pass abcd\x00efgh"):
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
