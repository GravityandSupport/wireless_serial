"""无需 USB 硬件的协议测试：校验线上字节、异常报文及命令交互。"""

import contextlib
import io
import queue
import unittest
from unittest.mock import Mock, patch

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
