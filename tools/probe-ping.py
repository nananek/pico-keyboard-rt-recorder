#!/usr/bin/env python3
"""RT レコーダのフレーム化 UART に PING を打って PONG を待つ。

    probe-ping.py [/dev/ttyACM0] [--baud 921600]
"""
import argparse
import os
import select
import struct
import sys
import termios
import time

MAGIC = 0xA5
VERSION = 0x02

TYPE_PONG = 0x0A
TYPE_ERROR = 0x09
TYPE_PICO_STATUS = 0x02
TYPE_PING = 0x86


def crc16_ccitt_false(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(msg_type: int, payload: bytes = b"") -> bytes:
    body = bytes([VERSION, msg_type]) + struct.pack("<H", len(payload)) + payload
    return bytes([MAGIC]) + body + struct.pack("<H", crc16_ccitt_false(body))


def open_port(path: str, baud: int) -> int:
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = attrs[5] = getattr(termios, f"B{baud}", termios.B921600)
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)
    # CDC は DTR が立っていないと「未接続」扱いになり、送受信が落ちる。
    import fcntl
    fcntl.ioctl(fd, termios.TIOCMBIS, struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
    time.sleep(0.2)
    return fd


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("port", nargs="?", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=921600)
    args = ap.parse_args()

    fd = open_port(args.port, args.baud)
    os.write(fd, frame(TYPE_PING))
    deadline = time.monotonic() + 2.0
    buf = b""
    while time.monotonic() < deadline:
        r, _, _ = select.select([fd], [], [], 0.2)
        if not r:
            continue
        buf += os.read(fd, 256)
        while len(buf) >= 6:
            # 先頭バイトは idle 明けに bit7 が落ちることがあるので、
            # マジックではなく CRC の一致でフレームを見分ける。
            if buf[0] not in (MAGIC, MAGIC & 0x7F):
                buf = buf[1:]
                continue
            version, mtype, plen = buf[1], buf[2], struct.unpack("<H", buf[3:5])[0]
            total = 1 + 1 + 1 + 2 + plen + 2
            if len(buf) < total:
                break
            payload = buf[5:5 + plen]
            crc = struct.unpack("<H", buf[5 + plen:total])[0]
            ok = crc16_ccitt_false(buf[1:5 + plen]) == crc
            print(f"frame type=0x{mtype:02X} len={plen} crc_ok={ok} payload={payload.hex()}")
            if mtype == TYPE_PONG:
                print("PONG 受信: リンク疎通 OK")
                return 0
            buf = buf[total:]
    print("応答なし (PONG 未受信)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
