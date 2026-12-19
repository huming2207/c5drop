#!/usr/bin/env python3
"""Pull AirDrop-cached files from ESP32-C5 PSRAM over USB Serial/JTAG (CDC-ACM)."""

import argparse
import base64
import glob
import os
import sys
import zlib
import serial


def auto_port():
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    if not ports:
        sys.exit("No /dev/cu.usbmodem* port found. Pass -p PORT.")
    return ports[0]


def cmd_ls(ser):
    ser.reset_input_buffer()
    ser.write(b"ls\n")
    files = []
    in_list = False
    while True:
        line = ser.readline().decode("utf-8", errors="replace").strip()
        if not line:
            break
        if line == "@@C5LS_BEGIN@@":
            in_list = True
        elif line == "@@C5LS_END@@":
            break
        elif in_list and line.startswith("@@C5FILE ") and line.endswith("@@"):
            body = line[len("@@C5FILE "):-2]
            parts = body.split(" ", 3)
            if len(parts) == 4:
                files.append((int(parts[0]), int(parts[1]), parts[2], parts[3]))
    return files


def cmd_get(ser, slot, out_dir):
    ser.reset_input_buffer()
    ser.write(f"get {slot}\n".encode())
    meta = None
    chunks = []
    while True:
        line = ser.readline().decode("utf-8", errors="replace").strip()
        if not line:
            sys.exit("Timeout waiting for ESP32-C5 response.")
        if line.startswith("@@C5ERR "):
            sys.exit(f"Device error: {line}")
        if line.startswith("@@C5GET_BEGIN ") and line.endswith("@@"):
            parts = line[len("@@C5GET_BEGIN "):-2].split(" ", 3)
            meta = (int(parts[0]), int(parts[1]), parts[2], parts[3])
        elif line.startswith("@@C5DATA ") and line.endswith("@@"):
            chunks.append(base64.b64decode(line[len("@@C5DATA "):-2]))
        elif line == "@@C5GET_END@@":
            break

    if not meta:
        sys.exit("Did not receive file header.")

    _, expected_size, expected_crc, name = meta
    data = b"".join(chunks)
    actual_crc = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"
    safe_name = os.path.basename(name) or f"file_{slot}.bin"
    out_path = os.path.join(out_dir, safe_name)
    with open(out_path, "wb") as f:
        f.write(data)
    ok = (len(data) == expected_size) and (actual_crc == expected_crc)
    print(f"Saved {out_path} ({len(data)} bytes, crc32={actual_crc}, ok={ok})")


def main():
    ap = argparse.ArgumentParser(description="ESP32-C5 AirDrop PSRAM file puller")
    ap.add_argument("-p", "--port", default=None, help="Serial port (default: auto /dev/cu.usbmodem*)")
    ap.add_argument("-o", "--out", default=".", help="Output directory")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("ls", help="List cached files")
    p_get = sub.add_parser("get", help="Download a file by slot index")
    p_get.add_argument("slot", type=int)
    sub.add_parser("pull-all", help="Download all cached files")
    sub.add_parser("clear", help="Clear all cached files on device")
    args = ap.parse_args()

    port = args.port or auto_port()
    with serial.Serial(port, 115200, timeout=5) as ser:
        if args.cmd == "ls":
            files = cmd_ls(ser)
            if not files:
                print("(no files cached)")
            for idx, size, crc, name in files:
                print(f"[{idx}] {name:40s} {size:10d} bytes  crc32={crc}")
        elif args.cmd == "get":
            cmd_get(ser, args.slot, args.out)
        elif args.cmd == "pull-all":
            for idx, _, _, _ in cmd_ls(ser):
                cmd_get(ser, idx, args.out)
        elif args.cmd == "clear":
            ser.write(b"clear\n")
            print(ser.readline().decode("utf-8", errors="replace").strip())


if __name__ == "__main__":
    main()
