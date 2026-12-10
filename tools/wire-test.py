#!/usr/bin/env python3
"""2 つの CDC（ブリッジ 2 台）間で UART が通っているかを確かめる。

両方にブリッジ・ファームを焼き、UART をクロス結線した状態で使う。

    wire-test.py /dev/ttyACM0 /dev/ttyACM1
    wire-test.py /dev/ttyACM0 /dev/ttyACM1 --reverse   # 逆向きも試す

A に書いて B で読む → A→B 方向。
B に書いて A で読む → B→A 方向（--reverse を付けるとこちらも自動で確認）。
"""
import argparse
import os
import select
import struct
import sys
import termios
import time
import fcntl


def open_port(path: str, baud: int = 921600) -> int:
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = attrs[5] = getattr(termios, f"B{baud}", termios.B921600)
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)
    fcntl.ioctl(fd, termios.TIOCMBIS,
                struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
    time.sleep(0.2)
    return fd


def read_some(fd: int, expect: int, timeout: float = 1.5) -> bytes:
    got = b""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and len(got) < expect:
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            got += os.read(fd, 256)
    return got


def one_way(tx_fd: int, rx_fd: int, label: str, payload: bytes) -> bool:
    termios.tcflush(rx_fd, termios.TCIFLUSH)
    os.write(tx_fd, payload)
    got = read_some(rx_fd, len(payload))
    print(f"{label}: 送信 {payload.hex()} / 受信 {got.hex() or '(なし)'}")
    return got == payload


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--reverse", action="store_true", help="B→A 方向も確認する")
    args = ap.parse_args()

    fa = open_port(args.a)
    fb = open_port(args.b)

    ok_ab = one_way(fa, fb, f"{args.a} → {args.b}", bytes(range(0x41, 0x49)))
    ok_ba = True
    if args.reverse:
        ok_ba = one_way(fb, fa, f"{args.b} → {args.a}", bytes(range(0x51, 0x59)))

    if ok_ab and ok_ba:
        print("UART 結線 OK（双方向）" if args.reverse else "UART 結線 OK（片方向）")
        return 0
    print("通らない方向があります。TX/RX のクロスを確認してください。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
