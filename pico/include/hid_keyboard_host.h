#ifndef PICO_KEYBOARD_RT_HID_KEYBOARD_HOST_H
#define PICO_KEYBOARD_RT_HID_KEYBOARD_HOST_H

#include <stdbool.h>
#include <stdint.h>

#include "keyboard_capture.h"
#include "mode_state.h"

typedef struct {
    uint32_t keyboard_mounts;
    uint32_t keyboard_unmounts;
    // Interfaces that are neither the armed Boot Keyboard nor a relative mouse
    // claimed by hid_mouse_host.c (absolute mouse, joystick, second device...).
    uint32_t unsupported_mounts;
    uint32_t report_callbacks;
    uint32_t receive_requests;
    uint32_t receive_errors;
} pico_hid_keyboard_host_stats_t;

// Must run before the TinyUSB host stack is initialized so Boot protocol is
// selected during HID enumeration.
void pico_hid_keyboard_host_init(
    pico_keyboard_capture_t *capture,
    pico_mode_state_t *mode);

// This module owns the single TinyUSB host callback surface
// (tuh_hid_mount_cb/umount_cb/report_received_cb) and delegates relative-mouse
// interfaces to hid_mouse_host.c, which cannot register callbacks of its own.
// Initialize both adapters before tusb_init().

bool pico_hid_keyboard_host_is_mounted(void);

pico_hid_keyboard_host_stats_t pico_hid_keyboard_host_get_stats(void);

#endif  // PICO_KEYBOARD_RT_HID_KEYBOARD_HOST_H
