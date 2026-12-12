# Real-time design

The Pico main loop is the only context allowed to parse UART frames or change
the mode state. UART0 RX uses a bounded single-producer/single-consumer byte
ring. The interrupt handler drains the FIFO, counts framing/parity/overrun
errors, and returns; it never blocks, allocates, invokes TinyUSB, or sends HID.
The hardware RX FIFO itself is enabled (32 bytes) before the IRQ line is, so
one interrupt entry can take up to 32 characters -- roughly 347us of input at
921600 baud -- instead of the single holding register's ~10.8us one-character
window, and any receive-error bits latched before the IRQ was enabled are
cleared so a stale overrun is never mistaken for a live fault.
Ring overflow and hardware errors are latched for main-loop handling.
The ring holds 512 bytes: more than seven maximum-size 71-byte frames and
about 5.5 ms of continuous 921600-baud 8-N-1 input, while the main loop's
normal sleep interval is 1 ms.

## Clock configuration and timing accuracy

Verified against the pinned toolchain (Pico SDK 2.2.0) rather than assumed,
per Issue #26:

- `clk_peri = 150,000,000 Hz` exactly. The SDK's default
  `runtime_init_clocks()` (`src/rp2_common/pico_runtime_init/runtime_init_clocks.c`)
  configures `clk_sys` from an exact-integer PLL multiply of the 12MHz XOSC
  (FBDIV=125, POSTDIV1 x POSTDIV2=10 -> 150MHz exactly, per RP2350's
  `platform_defs.h` defaults) and `clk_peri = clk_sys` undivided. Nothing in
  this repo overrides it: `pico/CMakeLists.txt` has no
  `set_sys_clock_khz`/`clock_configure` call, and Pico-PIO-USB (pinned via
  TinyUSB's `get_deps.py`) doesn't require a specific clock either -- its
  `pio_usb_host.c` reads `clock_get_hz(clk_sys)` at init and computes a
  fractional PIO clock divider from whatever it is.
- `clk_ref = 12,000,000 Hz` (the XOSC), undivided. `time_us_64()`'s TICKS
  block derives from `clk_ref` (`start_all_ticks()`, same SDK file), entirely
  independent of `clk_sys`/`clk_peri`; 1us hardware resolution. Every
  timestamp cited in this file (`time_us_64()` at the TinyUSB host callback,
  `playback_start_us`, deadline math) is therefore unaffected by whatever
  `clk_peri` ends up driving the UART at.
- **UART divisor error at 921600 baud:** re-derived from the SDK's actual
  `uart_set_baudrate()` algorithm (`src/rp2_common/hardware_uart/uart.c`),
  not an idealized formula. At `clk_peri=150,000,000`: `baud_ibrd=10`,
  `baud_fbrd=11`, achieved rate `(4x150,000,000)/(64x10+11) =
  600,000,000/651 ~= 921,659 Hz`, error **+64 ppm (+0.0064%)** -- well inside
  the ~2% an 8-N-1 frame tolerates before a receiver risks sampling the
  wrong bit near the end of a byte.
- **RECORD-mode capture jitter:** `pico/src/main.c`'s main loop calls
  `tud_task()`/`tuh_task()` once per iteration -- this is where
  `time_us_64()` is sampled, at the top of `tuh_hid_report_received_cb` in
  both host adapters (`hid_keyboard_host.c`, `hid_mouse_host.c`), so keyboard
  and mouse capture use the same boundary. Before Issue #26, every non-PLAYING mode
  slept `sleep_ms(1u)` between iterations, bounding this codebase's own
  scheduling jitter at up to ~1ms per captured event. RECORD now sleeps
  `PICO_RECORD_LOOP_INTERVAL_US` (200us, `pico/include/hardware_config.h`)
  instead, tightening that bound to ~200us (main.c's mode-keyed sleep
  branch at the end of the loop). Full `tight_loop_contents()` (as used for
  PLAYING) was considered and rejected for RECORD: a recording's duration is
  user-controlled and can run far longer than a bounded PLAYING run, so an
  unbounded 100%-CPU/power cost isn't warranted the way it is for PLAYING's
  bounded, latency-critical dispatch.
- **This jitter is layered on top of, not instead of, a separate
  uncontrollable floor:** Pico-PIO-USB's host role sets each endpoint's
  polling cadence directly from the connected device's descriptor
  (`pio_usb_host.c`: `ep->interval = d->interval`, i.e. USB `bInterval`) --
  a boot-protocol keyboard's own interrupt-endpoint polling interval
  (commonly several ms) bounds when a report is even available to poll,
  independent of anything in this codebase or the 200us tightening above.
  Shrinking this loop's own granularity below that floor has diminishing
  returns on total physical-key-to-captured-event latency, but it does
  remove the variance our own scheduling adds on top of whatever that floor
  is -- the part actually within this project's control, and the part that
  directly perturbs recorded `dt_us` deltas.
- **Crystal: Abracon ABM8-272-T3**, confirmed from the official Raspberry Pi
  Pico 2 Datasheet's schematic (Appendix B, `RP-008299-DS`, labeled
  directly) and cross-checked against Abracon's own datasheet (issued
  2024-09-16, Drawing #456603), which lists it as approved for the RP2040
  and RP235x range. 12.000MHz center frequency; frequency tolerance at
  +25C **+/-30 ppm**; frequency stability over -40C..+85C (ref. +25C)
  **+/-30 ppm**; aging **+/-5 ppm/year** (1st year, @25+/-3C). Worst-case
  combined tolerance+stability (~60 ppm) accumulates ~60us of drift per
  *second* of elapsed time -- **~60ms accumulated over 1000 seconds
  (~16.7 minutes)** of continuous recording, not ~60us as a naive reading of
  "60 ppm over 1000 seconds" might suggest. That accumulation is a slow,
  smooth systematic skew in the absolute time base, not per-event jitter, so
  it is the wrong quantity to compare directly against the RECORD-mode
  jitter bound above (a per-event, non-cumulative noise term): for a
  typical few-millisecond to few-hundred-millisecond gap between two
  consecutively captured events, 60 ppm contributes roughly a hundred
  nanoseconds to a few tens of microseconds of extra `dt_us` error -- one to four
  orders of magnitude below the jitter bound for realistic inter-keystroke
  intervals, only approaching the same order of magnitude for an atypical
  gap near a full second. Crystal drift is not a meaningful contributor to
  recorded inter-event timing at any recording length this project targets;
  it would only matter for an absolute wall-clock alignment this project
  does not attempt.
- **Hardware-level RX timestamp inside Pico-PIO-USB: investigated, not
  recommended.** A timestamp taken where `pio_usb.c`'s low-level RX path
  exits its busy-wait on the PIO hardware IRQ completion flag
  (`pp->pio_usb_rx->irq & IRQ_RX_COMP_MASK`) would sit closer to the wire
  than `tuh_hid_report_received_cb`; separately, PIO-USB's SOF generation is
  already a hardware-alarm-driven timer
  (`alarm_pool_add_repeating_timer_us(..., -1000, sof_timer, ...)`) and
  unaffected by main-loop jitter regardless. But threading an extra
  timestamp through to TinyUSB's fixed `tuh_hid_report_received_cb`
  signature has no clean extension point -- it would need either a custom
  TinyUSB HID driver shim or a fragile stashed-global hand-off, patched into
  two vendored third-party files (`pio_usb.c`/`pio_usb_host.c`, fetched via
  TinyUSB's `get_deps.py`, not tracked in this repo's own source) and
  re-verified across every future Pico-PIO-USB version bump. That ongoing
  maintenance cost, for a precision gain likely already dwarfed by the
  keyboard's own USB polling-interval floor above, isn't justified.

An opt-in `PICO_CLOCK_DEBUG_PRINT` build (`pico/CMakeLists.txt`,
`pico/src/clock_debug_test.c`) prints `clk_sys`/`clk_peri`/`clk_ref`/
`clk_usb` once at boot over UART0-as-stdio, to confirm the values above
against real hardware; see `docs/testing.md`.

Startup is safe by construction, with no separate hardware watchdog
involved: `pico_mode_state_init` always zero-initializes the mode state and
then explicitly sets `PICO_UART_MODE_PASS` before `main()` does anything
else with it, and both UART hardware init and the TinyUSB device/host stack
inits happen only after `pico_mode_state_init` has already run -- so no
physical or UART input can be processed before PASS is established. No code
in `pico/src` or `pico/include` uses a Pico-SDK reset-surviving RAM
annotation (`__uninitialized_ram` or similar), so every reset starts from a
clean, zero-initialized state with no stale mode, queue, or fault data
carried over. This satisfies Issue #10's "safe startup defaults" scope item
without any code change; the RP2350 hardware watchdog peripheral remains
explicitly out of scope, a candidate for a future issue.

The main loop resynchronizes on `0xA5`, validates version 2, bounded length,
CRC-16/CCITT-FALSE, direction/type, and payload shape. Valid commands enter a
small command queue. Invalid input never changes mode directly and causes a
safe UART-fault transition when the current mode is not PASS. TX frames use a
bounded ring and are drained only while UART hardware is writable. A full TX
ring drops an entire frame and increments `tx_dropped`; mode commands remain
safe because `MODE_SET` is idempotent and the Zero retries it if its
`MODE_CHANGED` acknowledgement is absent.

Physical reports are timestamped with `time_us_64()` at the TinyUSB host
callback. In both PASS and RECORD they are forwarded to the native HID device
from the same FIFO head, retried against a busy endpoint until it accepts, so
the device keeps working as a normal keyboard whether or not a recording is
running; in ARMED/PLAYING or ERROR they are discarded. RECORD additionally
emits one `RECORD_EVENT` frame carrying that Pico timestamp for each head --
sent the moment the head is first peeked, before that iteration's HID outcome
is known, so recording never waits on or is gated by HID readiness. A single
`read_index` cursor still drives both sinks: a `head_recorded` flag on the FIFO
tracks whether the current head's `RECORD_EVENT` has already gone out, so a
head retried multiple times against a busy HID endpoint still produces exactly
one `RECORD_EVENT`, and popping the head (only once HID accepts it) resets the
flag for the next one. A successful state change, abort, or a fault that
enters ERROR clears queued physical reports (and that flag) and sends an
all-zero release report; idempotent `MODE_SET(PASS)` retransmission and faults
received in PASS do neither. If the HID endpoint is temporarily busy, the
release is retried before any later physical report is forwarded. The loop
that successfully submits a release does not drain PASS/RECORD input, because
that submission consumes HID endpoint readiness; later reports remain queued
until a following loop accepts them. If submission fails they likewise remain
queued for retry, and in RECORD the already-sent `RECORD_EVENT` for that
queued head is never resent. UART event arrival is never a timing source.

Playback is an absolute-deadline feature: `PLAY_START` samples a Pico epoch
with `time_us_64()` once and hands that same value to both the scheduler
(`pico_playback_scheduler_start`, `pico/src/playback_scheduler.c`) and the
`PLAY_STARTED` reply, so future `QUEUE_EVENT` offsets are scheduled against
that one epoch. Each queued event's deadline is `playback_start_us +
offset_us`, computed fresh from the fixed epoch rather than chained from the
previous dispatch, so a late or retried dispatch never shifts later
deadlines. The scheduler arms exactly one RP2350 hardware alarm
(`add_alarm_at`) for the next deadline at a time; its ISR callback only does
an atomic store of a "fired" flag and returns immediately, never calling
TinyUSB. The main loop's unconditional `pico_playback_scheduler_task()` call
is the only place that reads that flag (or independently notices
`time_us_64() >= next_deadline_us`, a fallback that does not depend on the
alarm having fired), sends the head event's HID report, and re-arms the next
alarm; a busy HID endpoint is retried from the same still-queued head event
next call, mirroring the existing PASS-output retry pattern. While the mode
is PLAYING the main loop calls `tight_loop_contents()` instead of its usual
1 ms `sleep_ms`, trading 100% CPU use during playback for sub-millisecond
scheduling precision; every other mode keeps the 1 ms sleep.

That HID retry is bounded, because the retry itself cannot be detected by the
underrun watchdog: the head event stays queued, so the queue never looks
empty and the watchdog (which only measures an *empty* open sequence) can
never fire. An endpoint that stopped becoming ready -- a wedged device-side
endpoint, a host that stopped polling -- would therefore leave the run in
PLAYING forever, emitting no `PLAY_FINISHED`/`PLAY_ABORTED`/`PLAY_METRICS` at
all, which the UI can only show as "still playing". Once the same head event
has been rejected for `PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US` (250ms,
far above one 1 ms USB frame and far below the 2 s underrun watchdog), the
scheduler ends the run through its ordinary abort path: `PLAY_ABORTED` plus
one `PLAY_METRICS`, exactly as `PLAY_ABORT` produces. It then latches a stall
request that the main loop consumes via
`pico_playback_scheduler_take_stall_request()` and converts into ERROR, so
the transition (all-keys release, queue discard, physical input blocked until
a CRC-checked `MODE_SET(PASS)`) happens outside `task()` rather than re-entering
the mode state machine from inside the scheduler.

The queue draining to empty ends the run with `PLAY_FINISHED` only after
`QUEUE_END` has closed the sequence. If an open sequence becomes empty, the
scheduler stays running, increments its underrun count, and emits one
`PLAY_UNDERRUN` for that contiguous empty interval. A later `QUEUE_EVENT`
re-arms directly against its original `playback_start_us + offset_us`; neither
the epoch nor later deadlines move, and late arrival is visible in the
ordinary lateness metrics. `PLAY_ABORT`, a direct `MODE_SET(PASS)`, or a fault
entering ERROR while PLAYING ends the run early with `PLAY_ABORTED` instead,
in both terminal cases immediately followed by one `PLAY_METRICS` frame. The
scheduler accumulates dispatched_count, underrun_count, and
min/max/sum lateness in O(1) on every successful dispatch, and separately
keeps up to 2048 raw per-event lateness samples; p95/p99 are computed once,
at run end, by sorting that retained sample set (never on the hot path), so
per-event dispatch cost stays constant regardless of run length. See
`docs/protocol.md` for the exact `PLAY_STARTED`/`PLAY_FINISHED`/
`PLAY_ABORTED`/`PLAY_METRICS` payloads and reasons.

A hardware test run of 104 events measured min=12us, p95=17us, p99=18us, but
max=5051us, and that outlier is a known, accepted, event-0-only artifact
rather than a scheduling defect: `PLAY_START` handling calls
`pico_mode_state_play_start` (`pico/src/mode_state.c`), which sends the
ARMED->PLAYING transition's mandatory all-keys-release report (the same
blanket per-transition release documented above); the same command handler
then calls `pico_playback_scheduler_start` in that same main-loop iteration,
and its first dispatch targets event 0 (offset always 0) on that same
single-buffered native HID IN endpoint. The release is sent first in
program order, so it wins the endpoint; the scheduler's first `send_report`
call then finds it not-ready and falls into its ordinary HID-busy retry --
the same generic retry path any busy-endpoint dispatch already uses, not
special-cased logic. That retry is bounded by the next actual USB host poll
of the endpoint, i.e. by the HID descriptor's `bInterval=10`
(`pico/src/usb_descriptors.c`), not by main-loop speed (PLAYING already runs
`tight_loop_contents()`); a collision at random phase within a 10 ms polling
window averages ~5 ms, matching the measured 5051us. Events 1+ have no such
collision and dispatch with the scheduler's normal sub-20us precision, so
`max_lateness_us` alone is not a reliable proxy for steady-state real-time
quality on a run that includes this artifact -- `p95`/`p99`/`min` are.

Two fixes were considered and rejected. Skipping the release specifically on
the ARMED->PLAYING transition is, in fact, provably redundant today (ARMED
is only reachable via a transition that already released all keys), but
would conflict with the blanket, transition-independent safety invariant
above, which deliberately does not depend on that cross-transition reasoning
continuing to hold under future changes -- not worth trading a documented
safety guarantee for shaving off an already-negligible artifact. Lowering
the HID descriptor's `bInterval` below 10ms would shrink the worst case, but
would change USB bus characteristics for every report this device ever
sends just to fix one bounded, first-event-only artifact; 10ms is a
standard, conservative interval for a boot-protocol keyboard. A third,
non-blocking option -- deferring `playback_start_us` sampling until after
the release clears the endpoint -- was also considered and not pursued: it
would not reduce any real delay, only relabel which reported number absorbs
it.

The transient underrun above has no time bound of its own: as long as the
sequence stays open, the scheduler waits indefinitely for streamed refill.
The queue staying empty on an open sequence continuously past
`PICO_PLAYBACK_SCHEDULER_WATCHDOG_TIMEOUT_US` (2 seconds,
`pico/include/playback_scheduler.h`), checked once per main-loop iteration
while PLAYING (`pico/src/main.c`) via the pure query
`pico_playback_scheduler_watchdog_expired`, instead enters ERROR (reported
as `MODE_CHANGED(ERROR, UNDERRUN)`): releasing all keys, discarding the
queue, and blocking input until a CRC-checked `MODE_SET(PASS)` -- turning a
stall that never recovers into a safe stop instead of an indefinite wait.
See `docs/protocol.md` for the exact reason codes.

This is deliberately keyed off the scheduler's own queue state rather than
raw UART receive activity: Zero's credit-based feeder (`zero/app/playback.py`)
legitimately sends nothing for long stretches once it has queued everything
the Pico's buffer can currently hold (e.g. a whole short recording queued
before `PLAY_START`, or a streaming run waiting on the next real-time
dispatch to free capacity) -- silence on the wire is not by itself evidence
of a stalled or disconnected link. An actually-dead link only becomes an
operational problem once the queue would need refilling and does not get
it, which is exactly the condition above already detects; a genuine
transport-level fault (framing/parity/overrun, invalid frame) is separately
and unconditionally caught by the pre-existing
`pico_uart_transport_take_fault`/`pico_mode_state_uart_fault` path regardless
of mode.

The playback queue itself is a fixed-capacity ring buffer. `QUEUE_CLEAR` opens
a new sequence in ARMED; `QUEUE_EVENT` and `QUEUE_END` remain valid after
PLAY_START so Zero can refill and close a sequence while PLAYING. Each command
replies with `BUFFER_STATUS` (state plus queued/free slot counts), and dispatch
from a full open queue emits one additional status when the first slot becomes
free. Zero uses those credits with a bounded four-command pipeline: UART
acknowledgements and queue space control feeding, while Zero wall-clock sleeps
never schedule HID output. A `QUEUE_EVENT` beyond advertised capacity is a
protocol violation, not a silent drop. ARMED `QUEUE_END` also emits
`PLAY_READY`; PLAYING `QUEUE_END` does not. `PLAY_START` deliberately leaves
the queue intact — only `PLAY_ABORT`, a transition to PASS, or a fault entering
ERROR discards queued playback events, mirroring queued physical reports (and,
whenever the scheduler is running, first stopping it and reporting metrics so
far).
