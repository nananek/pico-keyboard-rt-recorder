#ifndef PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H
#define PICO_KEYBOARD_RT_HID_MOUSE_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// pico-kvm と同じレイアウト。
//   相対: buttons, dx, dy, wheel, pan        (5 バイト, HID インスタンス 1)
//   絶対: buttons, x u16 LE, y u16 LE, wheel (6 バイト, HID インスタンス 2)
//
// 3/4 バイトはホスト取り込み側でしか現れない HID ブートマウスの形式で、
// 5 バイトの相対レポートへ正規化してから capture / UART に載せる。
//   ブート: buttons, dx, dy                 (3 バイト)
//   ブート+ホイール: buttons, dx, dy, wheel (4 バイト)
enum {
    PICO_HID_MOUSE_REL_REPORT_LEN = 5u,
    PICO_HID_MOUSE_ABS_REPORT_LEN = 6u,
    PICO_HID_MOUSE_BOOT_REPORT_LEN = 3u,
    PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN = 4u,
};

bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_rel(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_abs(const uint8_t *report, size_t report_len);
bool pico_hid_mouse_send_release(void);

#endif
