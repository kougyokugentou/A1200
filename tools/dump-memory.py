#!/usr/bin/env python3

# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 kougyokugentou

import serial
import re
import time
import zlib
import sys
from pathlib import Path

# Configuration
PORT = "/dev/ttyACM0"
BAUD = 115200

START = 0x4007F800
SIZE = 0xCBB898
CHUNK = 0x1000

EXPECTED_CRC = 0x9E5C6758

MAX_RETRIES = 10
RETRY_DELAY = 2
RESPONSE_TIMEOUT = 60

PROMPT = b"redquark-six#"
TERMINATOR = "\r\n"

OUTPUT = (
    Path(__file__).resolve().parent.parent
    / "extracted/boot.img"
)

PATTERN = re.compile(
    rb"^([0-9a-fA-F]{8}):\s+"
    rb"((?:[0-9a-fA-F]{2} ){1,16})"
)


def drain_input(ser, quiet=1.0, timeout=30):
    data = bytearray()
    deadline = time.monotonic() + timeout
    last_received = time.monotonic()

    while time.monotonic() < deadline:
        block = ser.read(ser.in_waiting or 1)

        if block:
            data.extend(block)
            last_received = time.monotonic()

        elif time.monotonic() - last_received >= quiet:
            return bytes(data)

    raise TimeoutError(
        "Serial connection did not become quiet"
    )


def send_command(ser, command):
    for byte in (command + TERMINATOR).encode():
        ser.write(bytes([byte]))
        time.sleep(0.01)

    ser.flush()


def read_response(ser, expected):
    data = bytearray()
    deadline = time.monotonic() + RESPONSE_TIMEOUT

    while time.monotonic() < deadline:
        data.extend(
            ser.read(ser.in_waiting or 1)
        )

        position = data.find(expected)

        if position >= 0:
            end = data.find(
                PROMPT,
                position + len(expected)
            )

            if end >= 0:
                return bytes(data[position:end])

    raise TimeoutError(
        f"Expected response not received: {expected!r}\n"
        f"Last received: {bytes(data[-512:])!r}"
    )


def synchronize(ser):
    drain_input(ser)

    ser.write(b"\x03")
    ser.flush()

    drain_input(ser)

    send_command(ser, "version")

    read_response(
        ser,
        b"U-Boot 2014.07"
    )

    drain_input(ser)


def read_memory(ser, address, length):
    command = f"md.b {address:x} {length:x}"
    expected = f"{address:08x}:".encode()

    send_command(ser, command)

    response = read_response(ser, expected)

    result = bytearray()

    for line in response.splitlines():
        match = PATTERN.match(line)

        if not match:
            continue

        current = int(match.group(1), 16)
        expected_address = address + len(result)

        if current != expected_address:
            raise ValueError(
                f"Unexpected address: 0x{current:08x}, "
                f"expected 0x{expected_address:08x}"
            )

        result.extend(
            bytes.fromhex(match.group(2).decode())
        )

    if len(result) != length:
        raise ValueError(
            f"Expected {length} bytes, "
            f"got {len(result)}"
        )

    ser.write(b"\x03")
    ser.flush()

    drain_input(ser)

    return result


def read_memory_with_retry(ser, address, length):
    for attempt in range(1, MAX_RETRIES + 1):

        try:
            if attempt > 1:
                time.sleep(RETRY_DELAY)

                print(
                    "Resynchronizing with U-Boot...",
                    flush=True
                )

                synchronize(ser)

                print(
                    f"Retrying address 0x{address:08x}...",
                    flush=True
                )

            return read_memory(
                ser,
                address,
                length
            )

        except (TimeoutError, ValueError) as e:
            print(
                f"\nRead failed at 0x{address:08x}",
                flush=True
            )

            print(f"Reason: {e}")

            print(
                f"Attempt {attempt}/{MAX_RETRIES}",
                flush=True
            )

            if attempt == MAX_RETRIES:
                raise

    raise RuntimeError("Retry limit exceeded")


def file_crc32(path):
    crc = 0

    with path.open("rb") as f:
        while block := f.read(65536):
            crc = zlib.crc32(block, crc)

    return crc & 0xFFFFFFFF


def remote_crc32(ser, address, length):
    send_command(
        ser,
        f"crc32 {address:x} {length:x}"
    )

    response = read_response(
        ser,
        b"crc32 for"
    )

    match = re.search(
        rb"==>\s*([0-9a-fA-F]{8})",
        response
    )

    if not match:
        raise ValueError(
            "Unable to obtain remote CRC32"
        )

    return int(match.group(1), 16)


def format_time(seconds):
    seconds = int(seconds)

    hours, seconds = divmod(seconds, 3600)
    minutes, seconds = divmod(seconds, 60)

    return (
        f"{hours:02d}:"
        f"{minutes:02d}:"
        f"{seconds:02d}"
    )


def main():
    ser = serial.Serial(
        baudrate=BAUD,
        timeout=0.1,
        exclusive=True,
        xonxoff=False,
        rtscts=False,
        dsrdtr=False
    )

    ser.port = PORT
    ser.dtr = False
    ser.rts = False

    try:
        with ser:
            print(
                f"Connected to {PORT} "
                f"at {BAUD} baud"
            )

            print("Synchronizing with U-Boot...")

            synchronize(ser)

            print("Synchronization successful.")

            OUTPUT.parent.mkdir(
                parents=True,
                exist_ok=True
            )

            offset = (
                OUTPUT.stat().st_size
                if OUTPUT.exists()
                else 0
            )

            if offset > SIZE:
                raise ValueError(
                    "Existing file exceeds image size"
                )

            # Verify the current RAM image before dumping.
            print("Verifying source image CRC32...")

            source_crc = remote_crc32(
                ser,
                START,
                SIZE
            )

            print(
                f"Source CRC32:   {source_crc:08x}"
            )

            print(
                f"Expected CRC32: {EXPECTED_CRC:08x}"
            )

            if source_crc != EXPECTED_CRC:
                raise ValueError(
                    "Source image CRC32 mismatch. "
                    "RAM contents may have changed."
                )

            synchronize(ser)

            # Verify any existing partial dump.
            if offset:
                print("Verifying existing partial file...")

                with OUTPUT.open("rb") as f:
                    if f.read(8) != b"ANDROID!":
                        raise ValueError(
                            "Existing file has invalid signature"
                        )

                local_crc = file_crc32(OUTPUT)

                remote_crc = remote_crc32(
                    ser,
                    START,
                    offset
                )

                print(
                    f"Local CRC32:  {local_crc:08x}"
                )

                print(
                    f"Remote CRC32: {remote_crc:08x}"
                )

                if local_crc != remote_crc:
                    raise ValueError(
                        "Existing partial file CRC32 mismatch"
                    )

                synchronize(ser)

                print("Existing partial file verified.")

            print()
            print(f"Output: {OUTPUT}")
            print(f"Start address: 0x{START:08x}")
            print(f"Total size: {SIZE:,} bytes")
            print(f"Chunk size: {CHUNK:,} bytes")
            print(f"Resume offset: 0x{offset:x}")
            print(f"Maximum attempts: {MAX_RETRIES}")
            print(f"Response timeout: {RESPONSE_TIMEOUT}s")
            print()

            initial_offset = offset
            started = time.monotonic()

            with OUTPUT.open("ab") as f:
                while offset < SIZE:
                    length = min(
                        CHUNK,
                        SIZE - offset
                    )

                    data = read_memory_with_retry(
                        ser,
                        START + offset,
                        length
                    )

                    if offset == 0:
                        if not data.startswith(b"ANDROID!"):
                            raise ValueError(
                                "Android image signature missing"
                            )

                    # Only save successfully validated chunks.
                    f.write(data)
                    f.flush()

                    offset += len(data)

                    elapsed = time.monotonic() - started

                    transferred = (
                        offset - initial_offset
                    )

                    speed = (
                        transferred / max(elapsed, 0.001)
                    )

                    remaining = (
                        (SIZE - offset) / max(speed, 1)
                    )

                    print(
                        f"\r{offset:,}/{SIZE:,} bytes "
                        f"({offset / SIZE:.2%}) | "
                        f"{speed / 1024:.2f} KiB/s | "
                        f"ETA {format_time(remaining)}",
                        end="",
                        flush=True
                    )

            print("\nTransfer complete.")

        # Verify the complete local image.
        print("Verifying complete image...")

        crc = file_crc32(OUTPUT)

        print(f"Calculated CRC32: {crc:08x}")
        print(f"Expected CRC32:   {EXPECTED_CRC:08x}")

        if crc != EXPECTED_CRC:
            raise ValueError(
                "Final CRC32 mismatch"
            )

        print()
        print("SUCCESS: Factory boot image verified.")
        print(f"Saved to: {OUTPUT}")

        return 0

    except KeyboardInterrupt:
        print("\nInterrupted. Partial file retained.")
        return 130

    except (
        serial.SerialException,
        OSError,
        TimeoutError,
        ValueError
    ) as e:
        print(
            f"\nERROR: {e}",
            file=sys.stderr
        )

        print(
            "Partial file retained.",
            file=sys.stderr
        )

        print(
            f"Check port usage: sudo fuser -v {PORT}",
            file=sys.stderr
        )

        return 1


if __name__ == "__main__":
    sys.exit(main())
