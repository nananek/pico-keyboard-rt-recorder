#!/usr/bin/env python3
"""RT レコーダ（Pico クロックで時刻付き再生）を叩く薄いクライアント。

    from rtlink import RtLink
    with RtLink("/dev/ttyACM0") as r:
        r.ping()
        r.play([(0, r.key_report("d")), (1_340_000, r.key_report())])
        r.mouse_rel(40, -20)
        r.mouse_abs(16000, 8000)

再生は Pico 側の絶対時刻で行われるので、ホストの sleep 精度に依存しない。
"""
import os
import select
import struct
import time

MAGIC = 0xA5
VERSION = 0x02

T_PICO_STATUS = 0x02
T_ERROR = 0x09
T_PONG = 0x0A
T_MODE_CHANGED = 0x0B
T_QUEUE_CLEAR = 0x80
T_QUEUE_EVENT = 0x81
T_QUEUE_END = 0x82
T_PLAY_START = 0x83
T_STATUS_REQUEST = 0x85
T_PING = 0x86
T_MODE_SET = 0x87

STATE_PASS, STATE_RECORD, STATE_ARMED, STATE_PLAYING, STATE_ERROR = 0, 1, 2, 3, 4

# HID usage
MOD_NONE = 0x00
KEY_TAB = 0x2B
KEY_SPACE = 0x2C
KEY_ENTER = 0x28
KEY_ESC = 0x29
KEY_W, KEY_A, KEY_S, KEY_D = 0x1A, 0x04, 0x16, 0x07
KEY_F, KEY_Z = 0x09, 0x1D
KEY_LSHIFT = 0xE1


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(msg_type: int, payload: bytes = b"") -> bytes:
    body = bytes([VERSION, msg_type]) + struct.pack("<H", len(payload)) + payload
    return bytes([MAGIC]) + body + struct.pack("<H", crc16(body))


class RtLink:
    def __init__(self, port: str = "/dev/ttyACM0", baud: int = 921600, timeout: float = 2.0):
        self.fd = self._open(port, baud)
        self.timeout = timeout
        self.buf = b""
        self.state = None

    @staticmethod
    def _open(path: str, baud: int) -> int:
        import fcntl
        import termios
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

    # ---- 送信 -------------------------------------------------------
    def send(self, msg_type: int, payload: bytes = b"") -> None:
        os.write(self.fd, frame(msg_type, payload))

    def read_frames(self, timeout: float | None = None, first: bool = False):
        """受信フレームを (type, payload) で返す。first=True なら 1 個で戻る。"""
        out = []
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if not r:
                continue
            self.buf += os.read(self.fd, 4096)
            while len(self.buf) >= 6:
                if self.buf[0] not in (MAGIC, MAGIC & 0x7F):
                    self.buf = self.buf[1:]
                    continue
                plen = struct.unpack("<H", self.buf[3:5])[0]
                total = 5 + plen + 2
                if len(self.buf) < total:
                    break
                if crc16(self.buf[1:5 + plen]) != struct.unpack("<H", self.buf[5 + plen:total])[0]:
                    self.buf = self.buf[1:]
                    continue
                out.append((self.buf[2], self.buf[5:5 + plen]))
                self.buf = self.buf[total:]
                if first:
                    return out
        return out

    def _wait_for(self, types, timeout=1.0):
        """指定タイプのフレームが来るまで待つ。来たら (type, payload) を返す。"""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for msg_type, payload in self.read_frames(0.2, first=True):
                if msg_type in types:
                    return msg_type, payload
        return None

    # ---- 基本操作 ---------------------------------------------------
    def ping(self) -> bool:
        self.send(T_PING)
        return self._wait_for((T_PONG,), 1.0) is not None

    def status(self):
        self.send(T_STATUS_REQUEST)
        got = self._wait_for((T_PICO_STATUS,), 1.0)
        if got is None:
            return None
        payload = got[1]
        return {"state": payload[0], "faults": list(payload[1:])}

    def mode(self, target: int):
        """target の状態に落ち着くまで待つ（前の要求の応答を取り違えない）。"""
        self.send(T_MODE_SET, bytes([target]))
        deadline = time.monotonic() + 1.5
        last = None
        while time.monotonic() < deadline:
            got = self._wait_for((T_MODE_CHANGED,), 0.3)
            if got is None:
                continue
            state, reason = got[1][0], got[1][1]
            self.state = state
            last = (state, reason)
            if state == target or reason != 0:
                return last
        return last

    # ---- レポート生成 -----------------------------------------------
    @staticmethod
    def key_report(key: int = 0, modifier: int = MOD_NONE) -> bytes:
        return bytes([modifier, 0, key, 0, 0, 0, 0, 0])

    @staticmethod
    def rel_report(dx: int = 0, dy: int = 0, wheel: int = 0, pan: int = 0, buttons: int = 0) -> bytes:
        return struct.pack("<Bbbbb", buttons, dx, dy, wheel, pan)

    @staticmethod
    def abs_report(x: int = 0, y: int = 0, wheel: int = 0, buttons: int = 0) -> bytes:
        return struct.pack("<BHHb", buttons, x, y, wheel)

    # ---- 再生 -------------------------------------------------------
    def play(self, events, speed: float = 1.0, timeout: float | None = None):
        """events: [(offset_us, report_bytes), ...] を Pico の時計で再生する。"""
        # 直前の再生の PLAY_FINISHED / MODE_CHANGED が残っていると応答を取り違えるので、
        # バッファが空になるまで読み捨てる（最大 0.5 秒）
        for _ in range(10):
            if not self.read_frames(0.05):
                break
        if self.state != STATE_PASS:   # 既に PASS なら余計な遷移を挟まない
            self.mode(STATE_PASS)
        state = self.mode(STATE_ARMED)
        if state is None or state[0] != STATE_ARMED:
            raise RuntimeError(f"ARMED に入れません: {state}")
        self.send(T_QUEUE_CLEAR)
        self.read_frames(0.3, first=True)
        for offset_us, report in events:
            self.send(T_QUEUE_EVENT,
                      struct.pack("<Q", int(offset_us / speed)) + bytes([len(report)]) + report)
            # BUFFER_STATUS を 1 個受け取ってから次を送る（キュー溢れを防ぐ）
            self.read_frames(0.05, first=True)
        self.send(T_QUEUE_END)
        self.read_frames(0.3, first=True)
        self.send(T_PLAY_START)
        needed = (max((o for o, _ in events), default=0) / 1e6) + 2.0
        # PLAY_FINISHED / PLAY_ABORTED が来たら即戻る（締切まで待たない）
        end = []
        underruns = 0
        started = False
        deadline = time.monotonic() + (timeout if timeout is not None else needed)
        while time.monotonic() < deadline:
            frames = self.read_frames(0.3, first=True)
            if not frames:
                continue
            for msg_type, _ in frames:
                if msg_type == 0x05:            # PLAY_STARTED
                    started = True
                if msg_type == 0x08:            # PLAY_UNDERRUN
                    underruns += 1
                if started and msg_type in (0x06, 0x07):
                    end.extend(frames)
                    self.mode(STATE_PASS)
                    return end
            end.extend(frames)
        self.mode(STATE_PASS)
        if underruns:
            print(f"  (underrun {underruns} 回)")
        return end

    def key_hold(self, key: int, us: int, modifier: int = MOD_NONE, gap_us: int = 0):
        return self.play([(gap_us, self.key_report(key, modifier)),
                          (gap_us + us, self.key_report(0, modifier))])

    def mouse_rel(self, dx: int, dy: int, us: int = 20_000):
        return self.play([(0, self.rel_report(dx, dy)), (us, self.rel_report())])

    def mouse_abs(self, x: int, y: int, us: int = 20_000):
        return self.play([(0, self.abs_report(x, y)), (us, self.abs_report())])

    def tap_hold(self, key: int, modifier: int = MOD_NONE, hold_us: int = 30_000_000):
        """押しっぱなしにする。解放は release_all()（PASS へ戻す）。"""
        state = self.mode(STATE_ARMED)
        if state is None or state[0] != STATE_ARMED:
            raise RuntimeError(f"ARMED に入れません: {state}")
        self.send(T_QUEUE_CLEAR)
        self.read_frames(0.2)
        self.send(T_QUEUE_EVENT,
                  struct.pack("<Q", 0) + bytes([8]) + self.key_report(key, modifier))
        self.read_frames(0.2)
        self.send(T_QUEUE_EVENT,
                  struct.pack("<Q", hold_us) + bytes([8]) + self.key_report())
        self.read_frames(0.2)
        self.send(T_QUEUE_END)
        self.read_frames(0.2)
        self.send(T_PLAY_START)
        self.read_frames(0.2)
        return True

    def release_all(self):
        """PASS へ戻すとファームが全キー・ボタンを解放する。"""
        return self.mode(STATE_PASS)

    def click(self, button: int = 1, us: int = 80_000):
        return self.play([(0, self.rel_report(buttons=button)),
                          (us, self.rel_report())])

    def close(self):
        try:
            os.close(self.fd)
        except OSError:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


if __name__ == "__main__":
    import sys
    port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    with RtLink(port) as link:
        print("ping:", link.ping())
        print("status:", link.status())


class Timeline:
    """ホスト側で絶対時刻のイベント列を組み、Pico に一括で実行させる。"""

    def __init__(self):
        self.events = []
        self.t = 0

    def _add(self, report):
        self.events.append((self.t, report))

    def wait(self, us):
        self.t += int(us)
        return self

    def key(self, key, dur_us, modifier=0):
        self._add(RtLink.key_report(key, modifier))
        self.t += int(dur_us)
        self._add(RtLink.key_report())
        return self

    def tap(self, key, tap_us=20_000, modifier=0, settle_us=250_000):
        self.key(key, tap_us, modifier)
        self.t += int(settle_us)
        return self

    def rel(self, dx, dy, wheel=0, buttons=0):
        self._add(RtLink.rel_report(dx, dy, wheel, 0, buttons))
        return self

    def rel_release(self):
        self._add(RtLink.rel_report())
        return self

    def abs(self, x, y, wheel=0, buttons=0):
        self._add(RtLink.abs_report(x, y, wheel, buttons))
        return self

    def click(self, button=1, dur_us=80_000):
        self._add(RtLink.rel_report(buttons=button))
        self.t += int(dur_us)
        self._add(RtLink.rel_report())
        return self

    def play(self, link, speed=1.0, timeout=None):
        return link.play(self.events, speed=speed, timeout=timeout)

    def __len__(self):
        return len(self.events)
