"""Send a 64-byte vendor HID output report to the receiver every second."""

import argparse
import sys
import time


def build_report(sequence, message):
    payload = f"{message} #{sequence}".encode("utf-8")
    if len(payload) > 64:
        raise ValueError("Message with sequence number exceeds 64 UTF-8 bytes")
    # HIDAPI requires a zero Report ID byte even for unnumbered reports.
    return b"\x00" + payload.ljust(64, b"\x00")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vid", type=lambda x: int(x, 0), default=0x303A)
    parser.add_argument("--pid", type=lambda x: int(x, 0), default=0x4005)
    parser.add_argument("--serial", help="Select a receiver by serial number")
    parser.add_argument("--message", default="Hello ESP32 HID")
    parser.add_argument("--list", action="store_true", help="List matching HID devices and exit")
    args = parser.parse_args()
    try:
        import hid
    except ImportError:
        print("Missing hidapi. Run: python -m pip install -r host_pc/requirements.txt", file=sys.stderr)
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
            raise RuntimeError("Receiver HID not found. Check native USB connection and firmware.")
        if len(devices) != 1:
            raise RuntimeError("Multiple receivers found. Connect only one or select --serial.")
        device = hid.device()
        device.open_path(devices[0]["path"])
        print("Sending every 1 second. Press Ctrl+C to stop.")
        sequence = 1
        deadline = time.monotonic()
        while True:
            report = build_report(sequence, args.message)
            written = device.write(report)
            if written != len(report):
                raise RuntimeError(f"Incomplete HID write: {written}/{len(report)} bytes")
            print(f"TX #{sequence}: {report[1:].hex(' ')}", flush=True)
            sequence += 1
            deadline += 1.0
            # Avoid a burst of catch-up packets if a write stalls.
            if deadline < time.monotonic():
                deadline = time.monotonic() + 1.0
            time.sleep(max(0.0, deadline - time.monotonic()))
    except KeyboardInterrupt:
        print("\nStopped.")
        return 0
    except (OSError, RuntimeError, ValueError) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1
    finally:
        if device is not None:
            device.close()


if __name__ == "__main__":
    sys.exit(main())
