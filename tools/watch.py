#!/usr/bin/env python3
"""Talk to the watch over its USB cable.

  watch.py settime            set the watch to this computer's time
  watch.py shot out.png       save a screenshot
  watch.py cmd <command...>   run a console command (try: cmd help)

Needs pyserial, which the ESP-IDF Python environment provides (run tools/env.sh first).
"""
import argparse
import base64
import glob
import struct
import sys
import time
import zlib

import serial

PROMPT = b"watch>"


def find_port():
    """The first Espressif USB device; its /dev/ttyACM number changes when the watch restarts."""
    ports = sorted(glob.glob("/dev/serial/by-id/*Espressif*"))
    return ports[0] if ports else "/dev/ttyACM0"


def open_port(port):
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.2
    # The control lines double as reset (RTS) and boot-mode (DTR) signals. Linux raises both when the port
    # opens; dropping RTS first while DTR stays up, as ESP-IDF's monitor does, leaves the chip running.
    ser.rts = False
    ser.dtr = True
    ser.open()
    return ser


def run(ser, command, until=PROMPT, timeout=10.0):
    """Send one command; return everything printed up to `until` after the command echo."""
    ser.reset_input_buffer()
    ser.write(command.encode() + b"\n")
    data = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        data += ser.read(65536)
        start = data.find(command.encode())
        if start >= 0 and until in data[start + len(command):]:
            break
    else:
        raise TimeoutError(f"no answer to {command!r}; got {data[-200:]!r}")
    return data[start + len(command):].decode(errors="replace")


def write_png(path, width, height, rgb):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    rows = b"".join(b"\x00" + rgb[y * width * 3:(y + 1) * width * 3] for y in range(height))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(rows, 6)))
        f.write(chunk(b"IEND", b""))


def screenshot(ser, path):
    """The USB link can drop bytes, so rows are numbered: damaged rows are taken from another attempt."""
    rows, width, height = {}, 0, 0
    for _ in range(4):
        text = run(ser, "shot", until=b"#SHOT_END", timeout=60.0)
        for line in text.splitlines():
            parts = line.strip().split()
            if len(parts) == 3 and parts[0] == "#SHOT":
                width, height = int(parts[1]), int(parts[2])
            elif len(parts) == 2 and parts[0].isdigit() and width:
                try:
                    row = base64.b64decode(parts[1], validate=True)
                except ValueError:
                    continue
                if len(row) == width * 2 and int(parts[0]) < height:
                    rows.setdefault(int(parts[0]), row)
        if width and len(rows) == height:
            break
    else:
        raise ValueError(f"incomplete screenshot: {len(rows)} of {height} rows")
    rgb = bytearray()
    for y in range(height):
        row = rows[y]
        for i in range(0, width * 2, 2):
            pixel = row[i] | (row[i + 1] << 8)  # RGB565, low byte first
            r, g, b = pixel >> 11, (pixel >> 5) & 0x3F, pixel & 0x1F
            rgb += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
    write_png(path, width, height, bytes(rgb))
    print(f"saved {path} ({width}x{height})")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-p", "--port", default=find_port(), help="serial port (default: the first watch found)")
    sub = parser.add_subparsers(dest="action", required=True)
    sub.add_parser("settime")
    sub.add_parser("shot").add_argument("file")
    sub.add_parser("cmd").add_argument("words", nargs="+")
    args = parser.parse_args()

    ser = open_port(args.port)
    try:
        if args.action == "settime":
            # Send the next whole second right as it starts.
            target = int(time.time()) + 1
            time.sleep(max(0.0, target - time.time()))
            print(run(ser, f"time {target}").strip().splitlines()[0])
        elif args.action == "shot":
            screenshot(ser, args.file)
        else:
            print(run(ser, " ".join(args.words)).replace(PROMPT.decode(), "").strip())
    finally:
        ser.close()


if __name__ == "__main__":
    sys.exit(main())
