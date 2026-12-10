#ifndef PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H
#define PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { PICO_HID_MOUSE_REPORT_LEN = 4u };

// 4 バイトのマウスレポート: buttons, dx, dy, wheel
bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_release(void);

#endif
