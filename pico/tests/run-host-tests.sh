#!/bin/sh
set -eu

compiler="${CC:-cc}"
test_directory="$(mktemp -d "${TMPDIR:-/tmp}/pico-hid-tests.XXXXXX")"
trap 'rm -rf "$test_directory"' EXIT HUP INT TERM

test_root="$(dirname "$0")"
include_root="$test_root/../include"

build_and_run() {
    name="$1"
    shift
    "$compiler" -std=c11 -Wall -Wextra -Werror \
        -I"$include_root" "$@" -o "$test_directory/$name"
    "$test_directory/$name"
}

build_and_run hid_boot_keyboard \
    "$test_root/../src/hid_boot_keyboard.c" \
    "$test_root/hid_boot_keyboard_test.c"

build_and_run hid_report \
    "$test_root/../src/hid_report.c" \
    "$test_root/hid_report_test.c"

build_and_run hardware_config \
    -DBOARD_TUD_RHPORT=0 \
    -DBOARD_TUH_RHPORT=1 \
    -DPICO_DEFAULT_PIO_USB_DP_PIN=12 \
    "$test_root/hardware_config_test.c"

build_and_run keyboard_capture \
    "$test_root/../src/keyboard_capture.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/keyboard_capture_test.c"

build_and_run playback_queue \
    "$test_root/../src/playback_queue.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/playback_queue_test.c"

build_and_run uart_protocol \
    "$test_root/../src/uart_protocol.c" \
    "$test_root/uart_protocol_test.c"

build_and_run uart_transport \
    "$test_root/../src/uart_protocol.c" \
    "$test_root/../src/uart_transport.c" \
    "$test_root/uart_transport_test.c"

build_and_run mode_state \
    "$test_root/../src/mode_state.c" \
    "$test_root/mode_state_test.c"

build_and_run safety_release \
    "$test_root/../src/safety_release.c" \
    "$test_root/safety_release_test.c"

build_and_run main_dispatch \
    "$test_root/../src/keyboard_capture.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/mode_state.c" \
    "$test_root/../src/physical_report_dispatch.c" \
    "$test_root/../src/safety_release.c" \
    "$test_root/main_dispatch_test.c"

"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/keyboard_capture.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/mode_state.c" \
    "$test_root/../src/hid_keyboard_host.c" \
    "$test_root/../src/hid_mouse_host.c" \
    "$test_root/hid_keyboard_host_test.c" \
    -o "$test_directory/hid_keyboard_host"
"$test_directory/hid_keyboard_host"

# The mouse adapter shares the TinyUSB host callback surface with the keyboard
# adapter, so it is linked against the same pico/time.h and tusb.h stubs.
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/keyboard_capture.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/mode_state.c" \
    "$test_root/../src/hid_mouse_host.c" \
    "$test_root/hid_mouse_host_test.c" \
    -o "$test_directory/hid_mouse_host"
"$test_directory/hid_mouse_host"

# Device-side adapter: the tusb.h stub also declares tud_hid_ready() /
# tud_hid_report(), which this test defines as a recording fake, so it can
# assert "one call -> exactly one report" and that a busy endpoint is never
# touched (no retry, no keepalive inside the adapter).
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/hid_boot_keyboard.c" \
    "$test_root/../src/hid_keyboard_device.c" \
    "$test_root/hid_keyboard_device_test.c" \
    -o "$test_directory/hid_keyboard_device"
"$test_directory/hid_keyboard_device"

# Needs the pico/time.h alarm-API fakes under stubs/, like hid_keyboard_host
# above.
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/playback_queue.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/playback_scheduler.c" \
    "$test_root/playback_scheduler_test.c" \
    -o "$test_directory/playback_scheduler"
"$test_directory/playback_scheduler"

# Mixed report-length playback: one timeline carrying Boot Keyboard (8-byte),
# relative mouse (5-byte) and absolute mouse (6-byte) reports. Links the real
# frame codec, transport, mode state, queue and scheduler so a length-specific
# rejection anywhere on that path (which enters ERROR and leaves PLAY_START
# answering with MODE_CHANGED only) is caught without hardware.
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/playback_queue.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/playback_scheduler.c" \
    "$test_root/../src/uart_protocol.c" \
    "$test_root/../src/uart_transport.c" \
    "$test_root/../src/mode_state.c" \
    "$test_root/playback_mixed_report_len_test.c" \
    -o "$test_directory/playback_mixed_report_len"
"$test_directory/playback_mixed_report_len"

# UART0 bring-up: links the real uart_transport.c against fakes for the PL011
# register window and the NVIC. This is the only host cover for
# pico_uart_transport_hw_init(), and it pins the two bring-up invariants that
# a shallow RX path broke on hardware: the RX FIFO is enabled (and enabled
# before the IRQ line is), and stale RSR error bits are cleared before the
# handler can treat one as a live fault.
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/uart_protocol.c" \
    "$test_root/../src/uart_transport.c" \
    "$test_root/../src/uart_transport_pico.c" \
    "$test_root/uart_transport_pico_test.c" \
    -o "$test_directory/uart_transport_pico"
"$test_directory/uart_transport_pico"

# HID-stall escape hatch, end to end: the scheduler's bounded retry abort on a
# dead endpoint must reach Zero as PLAY_ABORTED + PLAY_METRICS and then become
# an ERROR transition (all-keys release, queue discarded, input blocked). Links
# the real frame codec, transport, queue, scheduler and mode state, and mirrors
# main.c's loop including the pico_playback_scheduler_take_stall_request()
# check, so the on-device "PLAY_STARTED arrives but the run never ends" symptom
# is covered without hardware.
"$compiler" -std=c11 -Wall -Wextra -Werror \
    -I"$test_root/stubs" -I"$include_root" \
    "$test_root/../src/playback_queue.c" \
    "$test_root/../src/hid_report.c" \
    "$test_root/../src/playback_scheduler.c" \
    "$test_root/../src/uart_protocol.c" \
    "$test_root/../src/uart_transport.c" \
    "$test_root/../src/mode_state.c" \
    "$test_root/playback_stall_error_test.c" \
    -o "$test_directory/playback_stall_error"
"$test_directory/playback_stall_error"
