#ifndef PICO_KEYBOARD_RT_HID_REPORT_H
#define PICO_KEYBOARD_RT_HID_REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The report length is the only wire-level discriminator that RECORD_EVENT,
// QUEUE_EVENT, and the physical capture FIFO share. It selects the native HID
// interface on output and the report layout on input, so the mapping lives in
// one place instead of being re-derived at each layer. See docs/protocol.md.
typedef enum {
    PICO_HID_REPORT_KIND_INVALID = 0,
    PICO_HID_REPORT_KIND_KEYBOARD,
    PICO_HID_REPORT_KIND_MOUSE_REL,
    PICO_HID_REPORT_KIND_MOUSE_ABS,
} pico_hid_report_kind_t;

// Maps a validated report length to its kind: 8 = Boot Keyboard,
// 5 = relative mouse, 6 = absolute mouse. Every other length (including the
// 3/4-byte boot-mouse form, which input paths normalize before this point)
// yields PICO_HID_REPORT_KIND_INVALID.
pico_hid_report_kind_t pico_hid_report_kind_from_len(size_t report_len);

#endif  // PICO_KEYBOARD_RT_HID_REPORT_H
