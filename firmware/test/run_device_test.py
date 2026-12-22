#!/usr/bin/env python3
"""Start device_test on a connected Pico and show its report (see device_test.c)."""

import sys
import time

import serial
from serial.tools import list_ports


def main() -> int:
    ports = [p.device for p in list_ports.comports() if p.vid == 0x2E8A]
    port = sys.argv[1] if len(sys.argv) > 1 else ports[0] if ports else None
    if port is None:
        print("no Pico found")
        return 2
    with serial.Serial(port, 115200, timeout=1) as ser:
        ser.dtr = True
        time.sleep(0.5)
        ser.reset_input_buffer()
        ser.write(b"r")
        last = time.monotonic()
        while time.monotonic() - last < 60:  # longest silence: all decoder images
            line = ser.readline().decode("ascii", "replace").strip()
            if not line:
                continue
            last = time.monotonic()
            print(line, flush=True)
            if line.startswith("device tests:"):
                return 0 if line.endswith("OK") else 1
    print("no answer. Is device_test.uf2 flashed?")
    return 2


if __name__ == "__main__":
    sys.exit(main())
