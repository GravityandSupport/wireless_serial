"""测试流式拆帧和统计，不占用真实串口。"""

import contextlib
import io
import threading
import time
import unittest
from types import SimpleNamespace

from serial_link_test import FrameParser, HEADER, build_frame, payload_for, run_direction


MARKER = b"SERIALTEST12"


class FakePort:
    def __init__(self, name):
        self.port = name
        self.buffer = bytearray()
        self.lock = threading.Lock()
        self.peer = None
        self.drop_sequence = None
        self.short_write = False

    @property
    def in_waiting(self):
        with self.lock:
            return len(self.buffer)

    def reset_input_buffer(self):
        with self.lock:
            self.buffer.clear()

    def read(self, size):
        with self.lock:
            data = bytes(self.buffer[:size])
            del self.buffer[:size]
        if not data:
            time.sleep(.001)
        return data

    def write(self, data):
        if self.drop_sequence is not None and len(data) >= HEADER.size:
            if HEADER.unpack_from(data)[1] == self.drop_sequence:
                return len(data)
        count = min(7, len(data)) if self.short_write else len(data)
        with self.peer.lock:
            self.peer.buffer.extend(data[:count])
        return count


class SerialLinkTests(unittest.TestCase):
    def test_arbitrary_chunk_boundaries(self):
        stream = b"".join(build_frame(MARKER, i, 64) for i in range(4))
        for chunk_size in (1, 7, 64, len(stream)):
            parser = FrameParser(MARKER, 64)
            frames = []
            for offset in range(0, len(stream), chunk_size):
                frames.extend(parser.feed(stream[offset:offset + chunk_size]))
            self.assertEqual(frames, [(i, payload_for(i, 64)) for i in range(4)])
            self.assertEqual(parser.raw_bytes, len(stream))
            self.assertEqual(parser.discarded, 0)
            self.assertEqual(parser.buffer, b"")

    def test_corruption_and_character_loss_resynchronize(self):
        first = bytearray(build_frame(MARKER, 0, 64))
        damaged = bytearray(first)
        damaged[HEADER.size + 5] ^= 0x40
        for broken in (bytes(damaged), bytes(first[:30] + first[31:]),
                       bytes(first[:30] + b"!" + first[30:])):
            parser = FrameParser(MARKER, 64)
            frames = parser.feed(broken + build_frame(MARKER, 1, 64))
            self.assertEqual(frames, [(1, payload_for(1, 64))])
            self.assertGreaterEqual(parser.bad_crc, 1)
            self.assertGreater(parser.discarded, 0)

    def test_wrong_length_then_valid_frame(self):
        broken = bytearray(build_frame(MARKER, 0, 64))
        broken[HEADER.size - 1] = 63
        parser = FrameParser(MARKER, 64)
        self.assertEqual(parser.feed(broken + build_frame(MARKER, 1, 64)),
                         [(1, payload_for(1, 64))])
        self.assertEqual(parser.bad_length, 1)

    def test_noise_memory_is_bounded_and_partial_marker_survives(self):
        parser = FrameParser(MARKER, 64)
        parser.feed(b"x" * 100000 + MARKER[:5])
        self.assertLess(len(parser.buffer), len(MARKER))
        self.assertEqual(parser.feed(build_frame(MARKER, 0, 64)[5:]),
                         [(0, payload_for(0, 64))])

    def run_fake(self, drop=None, short=False):
        source, destination = FakePort("A"), FakePort("B")
        source.peer = destination
        source.drop_sequence = drop
        source.short_write = short
        args = SimpleNamespace(count=5, size=64, interval=0, timeout=.1)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = run_direction(source, destination, args)
        return result, output.getvalue()

    def test_success_with_partial_writes(self):
        result, output = self.run_fake(short=True)
        self.assertTrue(result)
        self.assertIn("有效接收 5", output)
        self.assertIn("净字节缺口 0", output)
        self.assertIn("单向整帧延时", output)

    def test_whole_frame_loss_is_reported(self):
        result, output = self.run_fake(drop=2)
        self.assertFalse(result)
        self.assertIn("有效接收 4", output)
        self.assertIn("未通过校验/未到达 1 帧", output)
        self.assertIn("净字节缺口 86", output)
        self.assertIn("最多 20 个）：2", output)


if __name__ == "__main__":
    unittest.main()
