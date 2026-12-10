#ifndef PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H
#define PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// pico-kvm と同じレイアウト。
//   相対: buttons, dx, dy, wheel, pan        (5 バイト, HID インスタンス 1)
//   絶対: buttons, x u16 LE, y u16 LE, wheel (6 バイト, HID インスタンス 2)
enum {
    PICO_HID_MOUSE_REL_REPORT_LEN = 5u,
    PICO_HID_MOUSE_ABS_REPORT_LEN = 6u,
};

bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_rel(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_abs(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_release(void);

#endif
