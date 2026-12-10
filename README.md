# Pico Keyboard Real-time Recorder

Pico Keyboard Real-time Recorder uses a Raspberry Pi Pico 2 as the real-time
USB keyboard engine and a Pi Zero 2 W as the controller, storage service, and
web interface. The Pico owns capture timestamps, playback timing, USB HID, and
safety state. The Zero supplies framed future events and mode commands.

## Current status

The firmware has a Pico-PIO-USB Boot Keyboard and relative-mouse host on **GP12
D+ / GP13 D-**, the native HID device (keyboard + relative + absolute mouse
interfaces), and a binary UART0 transport on **GP0 TX / GP1 RX**. Mouse reports
are normalized to a 5-byte relative layout at the host callback, so PASS,
RECORD, and playback all dispatch on `report_len` alone.
UART RX interrupt work is bounded to FIFO draining into a byte ring. The main
loop validates version-2 frames and CRC, handles `MODE_SET (0x87)`, emits
`MODE_CHANGED (0x0B)`, and enforces PASS/RECORD/ARMED/PLAYING/ERROR safety
transitions. Mode is selected only through validated UART commands.

## Architecture

```text
Physical keyboard -> Pico PIO-USB host -> (PASS or RECORD) Pico USB HID -> PC
                                      -> (RECORD) UART0 -> Pi Zero
Pi Zero -- UART0 MODE_SET/queue frames --> Pico main-loop state machine
```

The Pico timestamp is sampled at the TinyUSB host callback, never at UART
receive time. See [docs/architecture.md](docs/architecture.md),
[docs/realtime-design.md](docs/realtime-design.md), and
[docs/protocol.md](docs/protocol.md).

## Build and test

Use Pico SDK 2.2.0 (with TinyUSB and its pinned Pico-PIO-USB dependency):

```sh
git clone https://github.com/raspberrypi/pico-sdk.git
git -C pico-sdk submodule update --init lib/tinyusb
python3 pico-sdk/lib/tinyusb/tools/get_deps.py rp2040
export PICO_SDK_PATH=/path/to/pico-sdk
cmake -S pico -B pico/build -G Ninja -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=Release
cmake --build pico/build --target pico_keyboard_hid
sh pico/tests/run-host-tests.sh
```

## Pi Zero recorder CLI

The Zero recorder stores only the timestamps supplied by Pico UART
`RECORD_EVENT` frames; it never substitutes serial receive time. It requires
Python 3.10+ and PySerial:

```sh
python3 -m pip install -r zero/requirements.txt
cd zero
python3 -m unittest discover -s tests -v

# The recorder remains in PASS unless `record` is explicitly requested.
PYTHONPATH=. python3 -m app --recordings-dir recordings record hello --device /dev/serial0
# Press Ctrl-C to request PASS, receive its acknowledgement, and publish hello.json.
PYTHONPATH=. python3 -m app --recordings-dir recordings list
PYTHONPATH=. python3 -m app --recordings-dir recordings dump hello
PYTHONPATH=. python3 -m app --recordings-dir recordings play hello --device /dev/serial0
PYTHONPATH=. python3 -m app stop --device /dev/serial0
```

`record`, `play`, `stop`, `list`, and `dump` print JSON. `record` only atomically
publishes a file after a successful `MODE_SET(PASS)` acknowledgement. Invalid
UART frames, Pico errors, disconnection, rejected/timed-out transitions, and
unsafe recording names leave no partial recording. Saved names allow only
ASCII letters, digits, `.`, `_`, and `-`, so they cannot escape the recordings
directory.

`play` expands saved `dt_us` values to absolute Pico-relative offsets,
prebuffers at least 500 ms (or the whole shorter recording), and streams the
remainder against Pico `BUFFER_STATUS` credits with a bounded pipeline. The
Pico remains the only HID scheduler; Zero never sleeps until an event deadline.
Normal completion and Ctrl-C abort both consume playback metrics and return to
PASS before closing the serial port. Use `--speed` to scale offsets and
`--prebuffer-ms` to request a larger initial reserve.

## Zero web API and service lifecycle

`zero/app/web.py` exposes the same recording/playback machinery over HTTP
with FastAPI, for the web UI and for headless control. `zero/app/controller.py`
owns the one persistent `PicoTransport` and enforces at most one active
recording or playback session:

```sh
cd zero
python3 -m pip install -r requirements.txt
ZERO_SERIAL_DEVICE=/dev/serial0 python3 -m uvicorn app.web:app --host 0.0.0.0 --port 8000
```

- `GET /api/status` reports `PASS`/`RECORD`/`ARMED`/`PLAYING`/`ERROR`, plus a
  `diagnostics` object (Pico buffer occupancy, and, while a session is
  active, its live playback position/underrun counts or recorded event
  count).
- `GET /api/ws`: a WebSocket that periodically pushes the same status/
  diagnostics payload, for the web UI's live updates.
- `GET /api/recordings`, `GET /api/recordings/{name}/download`.
- `POST /api/recordings/{name}/record`, `POST /api/record/stop`.
- `POST /api/recordings/{name}/play` (body: `speed`, `prebuffer_ms`,
  `playback_timeout`), `POST /api/playback/stop`.
- `POST /api/recordings/{name}/rename` (body: `new_name`),
  `DELETE /api/recordings/{name}` -- both reject the recording currently
  being recorded or played.
- `POST /api/stop`: abort whatever is active and reconcile to PASS.

A static single-page UI (`zero/static/`, no build step) is served at `/` by
the same app: it drives every action above from a browser and shows the
Pico/mode status, recordings list, and the live buffer/position diagnostics
over that WebSocket, including a distinct visual treatment for `ERROR` and
underrun states.

On startup and shutdown the app reconciles the Pico to PASS with a
CRC-checked `MODE_SET(PASS)` (never GPIO), covering a service restart while
the Pico is still ARMED/RECORD/PLAYING. A `stop`/shutdown request while a
playback is mid-stream interrupts it cooperatively (`PicoTransport.cancel_event`)
rather than waiting for it to finish naturally. `zero/systemd/pico-keyboard-recorder.service`
runs this under systemd with `Restart=on-failure`, forwarding `SIGTERM` into
the same shutdown reconciliation.

The optional `PICO_HID_DEMO_TEST=ON` build sends one safe A press/release after
device enumeration. The normal firmware is UART-enabled and has no textual
capture diagnostic.

The optional `PICO_PLAYBACK_SCHED_TEST=ON` build is a self-contained playback
scheduler benchmark: with no UART traffic attached, it drives itself through
PASS -> ARMED -> `PLAY_START` and dispatches 1000 synthetic events at a 10 ms
nominal spacing, then reports the resulting `PLAY_FINISHED`/`PLAY_METRICS`
pair over UART0 for the real-time acceptance record described in
[docs/testing.md](docs/testing.md) (hardware acceptance step 11).

The optional `PICO_CLOCK_DEBUG_PRINT=ON` build prints `clk_sys`/`clk_peri`/
`clk_ref`/`clk_usb` once at boot over UART0-as-stdio, to verify the clock
chain documented in [docs/realtime-design.md](docs/realtime-design.md)
("Clock configuration and timing accuracy") against real hardware. It claims
UART0 for SDK stdio instead of the binary protocol, so it is never flashed
onto a Zero-integrated setup. Docker reproduces host tests and normal/demo
UF2 builds:

```sh
docker build --target verify --tag pico-keyboard-verify .
```

## Wiring and acceptance

Connect the physical keyboard to the protected 5 V/VBUS path described in
[docs/wiring.md](docs/wiring.md). Cross UART TX/RX between Pico and Zero and
share ground; do not connect a mode wire. Follow [docs/testing.md](docs/testing.md)
for protocol, pass-through, recording, fault-injection, and web API/service
lifecycle checks.

## License

This project is licensed under the [MIT License](LICENSE).
