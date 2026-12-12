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

T_RECORD_EVENT = 0x01
T_PICO_STATUS = 0x02
T_BUFFER_STATUS = 0x03
T_PLAY_READY = 0x04
T_PLAY_STARTED = 0x05
T_PLAY_FINISHED = 0x06
T_PLAY_ABORTED = 0x07
T_PLAY_UNDERRUN = 0x08
T_ERROR = 0x09
T_PONG = 0x0A
T_MODE_CHANGED = 0x0B
T_PLAY_METRICS = 0x0C
T_QUEUE_CLEAR = 0x80
T_QUEUE_EVENT = 0x81
T_QUEUE_END = 0x82
T_PLAY_START = 0x83
T_PLAY_ABORT = 0x84
T_STATUS_REQUEST = 0x85
T_PING = 0x86
T_MODE_SET = 0x87

MSG_NAMES = {
    T_RECORD_EVENT: "RECORD_EVENT",
    T_PICO_STATUS: "PICO_STATUS",
    T_BUFFER_STATUS: "BUFFER_STATUS",
    T_PLAY_READY: "PLAY_READY",
    T_PLAY_STARTED: "PLAY_STARTED",
    T_PLAY_FINISHED: "PLAY_FINISHED",
    T_PLAY_ABORTED: "PLAY_ABORTED",
    T_PLAY_UNDERRUN: "PLAY_UNDERRUN",
    T_ERROR: "ERROR",
    T_PONG: "PONG",
    T_MODE_CHANGED: "MODE_CHANGED",
    T_PLAY_METRICS: "PLAY_METRICS",
    T_QUEUE_CLEAR: "QUEUE_CLEAR",
    T_QUEUE_EVENT: "QUEUE_EVENT",
    T_QUEUE_END: "QUEUE_END",
    T_PLAY_START: "PLAY_START",
    T_PLAY_ABORT: "PLAY_ABORT",
    T_STATUS_REQUEST: "STATUS_REQUEST",
    T_PING: "PING",
    T_MODE_SET: "MODE_SET",
}

STATE_PASS, STATE_RECORD, STATE_ARMED, STATE_PLAYING, STATE_ERROR = 0, 1, 2, 3, 4

REASON_OK = 0
REASON_INVALID_TRANSITION = 1
REASON_INVALID_TARGET = 2
REASON_PROTOCOL_ERROR = 3
REASON_UART_FAULT = 4
REASON_ABORTED = 5
REASON_UNDERRUN = 6
REASON_FINISHED = 7

# Pico のコマンドリングは 8 エントリ。応答を待つ 4 本までを 1 窓にして、
# 途中で送った分の BUFFER_STATUS をまとめて回収する。
PIPELINE_WINDOW = 4
# 1 フレームに載り得る実用的な上限（ファームの MAX_PAYLOAD は 64）。
# これを超える長さは壊れたヘッダとみなして 1 バイト捨て、再同期する。
MAX_PAYLOAD = 256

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
        # play() の診断情報（metrics / outcome / 受信フレーム列）。呼び出し側は
        # 戻り値の形を変えずにこれで中身を覗ける。
        self.last_play = {
            "outcome": None, "playback_start_us": None, "metrics": None,
            "underruns": 0, "frames": [], "started": False, "mode_acked": False,
        }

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

    def _parse_buffer(self, out) -> None:
        """self.buf に入っている完全なフレームを out へ移す（バッファを使い切る）。"""
        while len(self.buf) >= 6:
            if self.buf[0] not in (MAGIC, MAGIC & 0x7F):
                self.buf = self.buf[1:]
                continue
            plen = struct.unpack("<H", self.buf[3:5])[0]
            if plen > MAX_PAYLOAD:          # 壊れたヘッダ: 1 バイト捨てて再同期
                self.buf = self.buf[1:]
                continue
            total = 5 + plen + 2
            if len(self.buf) < total:       # 後続のバイト待ち
                break
            if crc16(self.buf[1:5 + plen]) != struct.unpack("<H", self.buf[5 + plen:total])[0]:
                self.buf = self.buf[1:]
                continue
            out.append((self.buf[2], self.buf[5:5 + plen]))
            self.buf = self.buf[total:]

    def read_frames(self, timeout: float | None = None, first: bool = False):
        """受信フレームを (type, payload) のリストで返す。

        受信バッファに残っている完全なフレームを先に全部取り出し、足りない分だけ
        select() で待つ。1 回の read() に複数フレームが載っても（混在レポート長で
        PLAY_STARTED と PLAY_FINISHED が同じ読み出しに乗っても）取りこぼさない。
        first=True は 1 個以上たまった時点で戻る。
        """
        out = []
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            self._parse_buffer(out)
            if out and first:
                return out
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return out
            r, _, _ = select.select([self.fd], [], [], min(0.05, remaining))
            if not r:
                continue
            chunk = os.read(self.fd, 4096)
            if chunk:
                self.buf += chunk

    @staticmethod
    def _parse_buffer_status(payload):
        """BUFFER_STATUS: state u8, queued_count u16 LE, free_capacity u16 LE。"""
        if len(payload) < 5:
            return None
        state = payload[0]
        queued, free = struct.unpack("<HH", payload[1:5])
        return state, queued, free

    @staticmethod
    def _parse_metrics(payload):
        """PLAY_METRICS: 33 バイト固定。読めなければ None。"""
        if len(payload) < 32:
            return None
        (dispatched, underruns, min_late, max_late,
         sum_late, p95, p99) = struct.unpack("<IIiiqii", payload[:32])
        return {
            "dispatched_count": dispatched,
            "underrun_count": underruns,
            "min_lateness_us": min_late,
            "max_lateness_us": max_late,
            "sum_lateness_us": sum_late,
            "p95_lateness_us": p95,
            "p99_lateness_us": p99,
            "samples_truncated": payload[32] if len(payload) > 32 else 0,
        }

    def _fault(self, payload: bytes) -> RuntimeError:
        """ERROR フレームを例外にする。"""
        detail = payload.hex() if payload else "payload なし"
        return RuntimeError(f"Pico が ERROR を返しました: {detail}")

    def _drain_input(self, quiet: float = 0.05, total: float = 0.5) -> None:
        """届いているフレームを読み捨てる（quiet 秒の沈黙で打ち切り）。"""
        end = time.monotonic() + total
        while time.monotonic() < end:
            if not self.read_frames(quiet):
                return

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
    def _await_acks(self, count: int = 1, what: str = "", timeout: float = 1.0,
                    need_ready: bool = False):
        """QUEUE_* の応答を count 個ぶん消費し、最後の BUFFER_STATUS を返す。

        1 コマンドに BUFFER_STATUS が 1 個返る（順序保証）ので、個数だけ数えて
        他の型は読み飛ばす。1 回の read() に複数フレームが乗っても数え落とさない。
        need_ready=True なら PLAY_READY も待つ（ARMED の QUEUE_END だけ）。
        足りない型を名指しして例外にする。
        """
        deadline = time.monotonic() + timeout
        status = None
        got = 0
        ready = False
        seen = []
        while True:
            for msg_type, payload in self.read_frames(0.05, first=True):
                seen.append(MSG_NAMES.get(msg_type, f"0x{msg_type:02X}"))
                if msg_type == T_BUFFER_STATUS:
                    parsed = self._parse_buffer_status(payload)
                    if parsed is not None:
                        status = parsed
                        self.state = parsed[0]
                        got += 1
                elif msg_type == T_PLAY_READY:
                    ready = True
                elif msg_type == T_ERROR:
                    raise self._fault(payload)
                elif msg_type == T_PLAY_UNDERRUN and len(payload) >= 10:
                    self.last_play["underruns"] += 1
                elif msg_type == T_MODE_CHANGED and len(payload) >= 2:
                    self.state = payload[0]
                    if payload[0] == STATE_ERROR:
                        raise RuntimeError(
                            f"{what}: Pico が ERROR に入りました（reason={payload[1]}）")
            if got >= count and (ready or not need_ready):
                return status
            if time.monotonic() >= deadline:
                break
        missing = []
        if got < count:
            missing.append(f"BUFFER_STATUS x{count - got}")
        if need_ready and not ready:
            missing.append("PLAY_READY")
        got_names = ", ".join(seen) if seen else "なし"
        raise RuntimeError(
            f"{what} への応答が揃いません（未受信: {'/'.join(missing)} / 受信: {got_names}）")

    def _await_credit(self, timeout: float = 2.0) -> int:
        """キュー空きが 0 のとき、空きが戻った通知を待って空き数を返す。"""
        deadline = time.monotonic() + timeout
        seen = []
        while True:
            for msg_type, payload in self.read_frames(0.05, first=True):
                seen.append(MSG_NAMES.get(msg_type, f"0x{msg_type:02X}"))
                if msg_type == T_BUFFER_STATUS:
                    parsed = self._parse_buffer_status(payload)
                    if parsed is not None:
                        self.state = parsed[0]
                        if parsed[2] > 0:
                            return parsed[2]
                elif msg_type == T_PLAY_UNDERRUN and len(payload) >= 10:
                    self.last_play["underruns"] += 1
                    free = struct.unpack("<H", payload[8:10])[0]
                    if free > 0:
                        return free
                elif msg_type == T_ERROR:
                    raise self._fault(payload)
                elif msg_type == T_MODE_CHANGED and len(payload) >= 2:
                    self.state = payload[0]
                    if payload[0] == STATE_ERROR:
                        raise RuntimeError(
                            f"キュー空き待ちで Pico が ERROR に入りました（reason={payload[1]}）")
            if time.monotonic() >= deadline:
                break
        got = ", ".join(seen) if seen else "なし"
        raise RuntimeError(
            "キューの空き待ちがタイムアウトしました"
            f"（未受信: free_capacity>0 の BUFFER_STATUS/PLAY_UNDERRUN / 受信: {got}）")

    def _absorb_play_frame(self, msg_type: int, payload: bytes, st: dict) -> None:
        """PLAY_START 後に来るフレームを型で振り分ける（個数は仮定しない）。"""
        if msg_type == T_PLAY_STARTED:
            st["started"] = True
            if len(payload) >= 8:
                st["playback_start_us"] = struct.unpack("<Q", payload[:8])[0]
        elif msg_type == T_PLAY_FINISHED:
            st["outcome"] = "finished"
        elif msg_type == T_PLAY_ABORTED:
            st["outcome"] = "aborted"
        elif msg_type == T_PLAY_METRICS:
            st["metrics"] = self._parse_metrics(payload)
        elif msg_type == T_PLAY_UNDERRUN:
            st["underruns"] += 1
        elif msg_type == T_ERROR:
            st["fault"] = payload
        elif msg_type == T_MODE_CHANGED and len(payload) >= 2:
            state, reason = payload[0], payload[1]
            self.state = state
            if state == STATE_PLAYING:
                st["playing_ack"] = True          # PLAY_START が受理された
            elif state == STATE_ERROR:
                st["fault"] = payload
            elif reason in (REASON_FINISHED, REASON_ABORTED) and (
                    st["playing_ack"] or st["outcome"] is not None):
                st["mode_acked"] = True           # 今回の再生の終了通知
            elif reason in (REASON_INVALID_TRANSITION, REASON_INVALID_TARGET,
                            REASON_PROTOCOL_ERROR):
                st["rejected"] = (state, reason)  # PLAY_START が受け付けられなかった
            # それ以外（前回再生の残骸など）は読み飛ばす
        elif msg_type == T_BUFFER_STATUS:
            parsed = self._parse_buffer_status(payload)
            if parsed is not None:
                self.state = parsed[0]

    def play(self, events, speed: float = 1.0, timeout: float | None = None):
        """events: [(offset_us, report_bytes), ...] を Pico の時計で再生する。

        応答の型も個数も仮定しない。QUEUE_CLEAR/QUEUE_EVENT/QUEUE_END は
        BUFFER_STATUS（QUEUE_END は ARMED なので PLAY_READY も）で吸収し、
        PLAY_START 後は PLAY_STARTED / PLAY_FINISHED / PLAY_ABORTED /
        PLAY_METRICS / MODE_CHANGED / PLAY_UNDERRUN / BUFFER_STATUS を型で
        振り分ける。再生が終わらなければ何が来なかったかを例外に含める。
        """
        events = [(int(round(offset_us / speed)), bytes(report))
                  for offset_us, report in events]
        self.last_play = {
            "outcome": None, "playback_start_us": None, "metrics": None,
            "underruns": 0, "frames": [], "started": False, "mode_acked": False,
        }
        # 直前の再生の PLAY_FINISHED / MODE_CHANGED が残っていると応答を取り違えるので、
        # バッファが空になるまで読み捨てる
        self._drain_input()
        if self.state != STATE_PASS:   # 既に PASS なら余計な遷移を挟まない
            self.mode(STATE_PASS)
        state = self.mode(STATE_ARMED)
        if state is None or state[0] != STATE_ARMED:
            raise RuntimeError(f"ARMED に入れません: {state}")

        self.send(T_QUEUE_CLEAR)
        ack = self._await_acks(1, "QUEUE_CLEAR", 1.0)
        free = ack[2] if ack else 0

        sent = 0
        while sent < len(events):
            if free <= 0:
                free = self._await_credit()
            take = min(PIPELINE_WINDOW, free, len(events) - sent)
            for offset_us, report in events[sent:sent + take]:
                self.send(T_QUEUE_EVENT,
                          struct.pack("<Q", offset_us) + bytes([len(report)]) + report)
            # QUEUE_EVENT 1 個につき BUFFER_STATUS が 1 個、順序どおり返る
            ack = self._await_acks(take, "QUEUE_EVENT", 2.0)
            free = ack[2] if ack else 0
            sent += take

        self.send(T_QUEUE_END)
        # ARMED の QUEUE_END は PLAY_READY と BUFFER_STATUS の 2 個を返す（順序不同扱い）
        self._await_acks(1, "QUEUE_END", 1.0, need_ready=True)

        self.send(T_PLAY_START)
        duration = (max(o for o, _ in events) / 1e6) if events else 0.0
        wait = timeout if timeout is not None else duration + 2.0
        deadline = time.monotonic() + wait
        st = {"started": False, "playing_ack": False, "outcome": None,
              "mode_acked": False, "metrics": None, "underruns": 0,
              "fault": None, "rejected": None, "playback_start_us": None}
        frames = []
        while True:
            for msg_type, payload in self.read_frames(0.05, first=True):
                frames.append((msg_type, payload))
                self._absorb_play_frame(msg_type, payload, st)
            if st["fault"] is not None or st["rejected"] is not None:
                break
            if st["outcome"] is not None and st["mode_acked"]:
                break
            if time.monotonic() >= deadline:
                break

        self.last_play.update({
            "outcome": st["outcome"],
            "playback_start_us": st["playback_start_us"],
            "metrics": st["metrics"],
            "underruns": st["underruns"],
            "frames": frames,
            "started": st["started"],
            "mode_acked": st["mode_acked"],
        })

        def back_to_pass():
            try:
                if self.state != STATE_PASS:
                    self.mode(STATE_PASS)
            except Exception:
                pass

        if st["fault"] is not None:
            back_to_pass()
            raise self._fault(st["fault"])
        if st["rejected"] is not None:
            back_to_pass()
            raise RuntimeError(
                f"PLAY_START が受け付けられませんでした: "
                f"state={st['rejected'][0]}, reason={st['rejected'][1]}")
        if st["outcome"] is None:
            missing = []
            if not st["started"]:
                missing.append("PLAY_STARTED")
            missing.append("PLAY_FINISHED/PLAY_ABORTED")
            if st["metrics"] is None:
                missing.append("PLAY_METRICS")
            if not st["mode_acked"]:
                missing.append("MODE_CHANGED")
            got = ", ".join(MSG_NAMES.get(t, f"0x{t:02X}") for t, _ in frames) or "なし"
            self.state = None
            back_to_pass()
            raise RuntimeError(
                f"再生の終了が {wait:.1f} 秒以内に揃いません"
                f"（未受信: {'/'.join(missing)} / 受信: {got}）")
        if st["underruns"]:
            print(f"  (underrun {st['underruns']} 回)")
        back_to_pass()
        return frames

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
