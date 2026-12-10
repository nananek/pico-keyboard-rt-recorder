#ifndef PICO_KEYBOARD_RT_HID_MOUSE_HOST_H
#define PICO_KEYBOARD_RT_HID_MOUSE_HOST_H

#include <stdbool.h>
#include <stdint.h>

#include "keyboard_capture.h"
#include "mode_state.h"

typedef struct {
    uint32_t mouse_mounts;
    uint32_t mouse_unmounts;
    uint32_t unsupported_mounts;
    uint32_t report_callbacks;
    uint32_t receive_requests;
    uint32_t receive_errors;
    // Reports normalized from the 3/4-byte boot layout into the 5-byte
    // relative layout used by capture, UART, and the native HID output.
    uint32_t normalized_reports;
    // Reports whose length cannot be mapped onto the relative layout (for
    // example an absolute tablet, or a device using HID report IDs).
    uint32_t invalid_reports;
} pico_hid_mouse_host_stats_t;

// Must run before the TinyUSB host stack is initialized so Boot protocol (the
// 3/4-byte mouse report) is selected during HID enumeration. Follows the same
// contract as pico_hid_keyboard_host_init(); both share the single TinyUSB
// host and its one set of global callbacks.
void pico_hid_mouse_host_init(
    pico_keyboard_capture_t *capture,
    pico_mode_state_t *mode);

bool pico_hid_mouse_host_is_mounted(void);

pico_hid_mouse_host_stats_t pico_hid_mouse_host_get_stats(void);

// Per-interface handlers called by the shared TinyUSB host callbacks in
// hid_keyboard_host.c, because TinyUSB exposes only one global callback per
// event for the whole host stack. The mount handler returns true when the
// interface is a relative mouse this adapter claimed (mounted or deliberately
// refused); false means "not a mouse, let the keyboard adapter look at it".
bool pico_hid_mouse_host_mount_cb(
    uint8_t dev_addr,
    uint8_t instance,
    const uint8_t *report_desc,
    uint16_t desc_len);

void pico_hid_mouse_host_umount_cb(uint8_t dev_addr, uint8_t instance);

// Returns true when dev_addr/instance is the armed mouse interface. In that
// case the report has been normalized, captured (subject to the mode gate),
// and the receive request re-armed -- including for malformed reports, so one
// bad transfer cannot permanently stop the mouse.
bool pico_hid_mouse_host_report_received_cb(
    uint8_t dev_addr,
    uint8_t instance,
    const uint8_t *report,
    uint16_t report_len);

#endif  // PICO_KEYBOARD_RT_HID_MOUSE_HOST_H
