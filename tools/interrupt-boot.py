#!/usr/bin/env python3

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 kougyokugentou

import serial
import time
import sys

PORT = "/dev/ttyACM0"
BAUD = 115200
PROMPT = b"redquark-six#"

ser = serial.Serial(
    baudrate=BAUD,
    timeout=0.05,
    xonxoff=False,
    rtscts=False,
    dsrdtr=False,
    exclusive=True
)

ser.port = PORT
ser.dtr = False
ser.rts = False

try:
    with ser:
        print("Power on the A1200 now.")
        print("Waiting for U-Boot...")

        buffer = b""

        while True:
            if ser.in_waiting:
                data = ser.read(ser.in_waiting)
                print(data.decode(errors="replace"),
                      end="", flush=True)

                buffer = (buffer + data)[-256:]

                if PROMPT in buffer:
                    ser.write(b"\x15")
                    ser.flush()
                    print("\nU-Boot detected. Serial port released.")
                    break

            ser.write(b"s")
            time.sleep(0.05)

except KeyboardInterrupt:
    print("\nStopped. Serial port released.")

except (serial.SerialException, OSError) as e:
    print(f"\nERROR: Serial communication failed on {PORT}.",
          file=sys.stderr)
    print(f"Details: {e}", file=sys.stderr)
    print("\nCheck that:", file=sys.stderr)
    print("  - Picocom is not running.", file=sys.stderr)
    print("  - The Flipper is connected.", file=sys.stderr)
    print("  - You have permission to access the port (did you use sudo?).",
          file=sys.stderr)
    print(f"\nCheck port usage: sudo fuser -v {PORT}",
          file=sys.stderr)
    sys.exit(1)
