#!/usr/bin/env python3
"""RP2040 ブリッジ単体のループバック試験。

RP2040 の GP0(TX) と GP1(RX) を直結した状態で実行すると、
書いたバイトがそのまま返ってくる。

    loopback-test.py [/dev/ttyACM0]
"""
import os
import select
import sys
import termios
import time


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
    import fcntl
    import struct
    fcntl.ioctl(fd, termios.TIOCMBIS,
                struct.pack('I', termios.TIOCM_DTR | termios.TIOCM_RTS))
    time.sleep(0.2)
    return fd


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    fd = open_port(port)
    payload = bytes(range(0x40, 0x48))
    os.write(fd, payload)
    got = b""
    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline and len(got) < len(payload):
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            got += os.read(fd, 64)
    print(f"送信 {payload.hex()} / 受信 {got.hex() or '(なし)'}")
    if got == payload:
        print("ループバック OK: ブリッジは正常（問題は配線か RP2350 側）")
        return 0
    print("ループバックせず: GP0-GP1 が直結されているか、ブリッジの UART を確認")
    return 1


if __name__ == "__main__":
    sys.exit(main())
