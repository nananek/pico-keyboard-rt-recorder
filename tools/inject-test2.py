#!/usr/bin/env python3
"""キー・相対マウス・絶対マウスを UART から注入して、input ノードで観測する。

    inject-test2.py [/dev/ttyACM0]
"""
import glob
import os
import select
import struct
import sys
import threading
import time
import importlib.util

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("probe", os.path.join(HERE, "probe-ping.py"))
probe = importlib.util.module_from_spec(spec)  # type: ignore[assignment]
spec.loader.exec_module(probe)  # type: ignore[union-attr]

ARMED, PASS = 2, 0


def frame_stream(fd):
    buf = b""
    while True:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            yield None
            continue
        buf += os.read(fd, 4096)
        while len(buf) >= 6:
            if buf[0] not in (0xA5, 0x25):
                buf = buf[1:]
                continue
            plen = struct.unpack("<H", buf[3:5])[0]
            total = 5 + plen + 2
            if len(buf) < total:
                break
            ok = probe.crc16_ccitt_false(buf[1:5 + plen]) == struct.unpack(
                "<H", buf[5 + plen:total])[0]
            if not ok:
                buf = buf[1:]
                continue
            yield (buf[2], buf[5:5 + plen])
            buf = buf[total:]


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    kbd = glob.glob("/dev/input/by-id/*event-kbd")
    rel = glob.glob("/dev/input/by-id/*if01-event-mouse")
    absm = glob.glob("/dev/input/by-id/*if02-event-mouse")
    print("nodes:", [os.path.basename(p) for p in kbd + rel + absm])

    fd = probe.open_port(port, 921600)

    def send(t, p=b""):
        os.write(fd, probe.frame(t, p))
        time.sleep(0.05)

    events = []

    def watch(seconds):
        fds = {}
        for path in kbd + rel + absm:
            fds[os.open(path, os.O_RDONLY | os.O_NONBLOCK)] = os.path.basename(path)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            r, _, _ = select.select(list(fds), [], [], 0.05)
            for f in r:
                data = os.read(f, 24 * 64)
                for i in range(0, len(data) - 23, 24):
                    _, _, et, code, val = struct.unpack("<qqHHi", data[i:i + 24])
                    if et in (1, 2, 3):
                        events.append((fds[f], et, code, val))
        for f in fds:
            os.close(f)

    send(0x87, bytes([ARMED]))
    send(0x80)                                   # QUEUE_CLEAR
    send(0x81, struct.pack("<Q", 100_000) + bytes([8]) + bytes([0, 0, 0x07, 0, 0, 0, 0, 0]))
    send(0x81, struct.pack("<Q", 250_000) + bytes([8]) + bytes([0] * 8))
    send(0x81, struct.pack("<Q", 350_000) + bytes([5]) + bytes([0, 20, 10, 0, 0]))
    send(0x81, struct.pack("<Q", 450_000) + bytes([6]) + struct.pack("<BHHb", 0, 16000, 8000, 0))
    send(0x82)                                   # QUEUE_END
    send(0x83)                                   # PLAY_START

    th = threading.Thread(target=watch, args=(1.6,), daemon=True)
    th.start()
    saw = []
    t0 = time.monotonic()
    for item in frame_stream(fd):
        if item:
            saw.append((hex(item[0]), item[1].hex()))
        if time.monotonic() - t0 > 1.8:
            break
    th.join()
    send(0x87, bytes([PASS]))

    print("firmware:", saw)
    print(f"input events {len(events)}")
    for name, et, code, val in events[:16]:
        print(f"  {name} type={et} code={code} value={val}")

    kinds = {name.split("-")[-1] for name, _, _, _ in events}
    ok = bool(kbd and rel and absm) and any(e[1] == 3 for e in events) and any(
        e[1] == 1 for e in events)
    print("キー・相対・絶対すべて観測" if ok else "不足あり（上の一覧を確認）")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
