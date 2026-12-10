#include "hid_mouse_device.h"

#include "tusb.h"

// HID インスタンス: 0 = ブートキーボード, 1 = 相対マウス, 2 = 絶対マウス。
// どちらもレポート ID は使わない。
bool pico_hid_mouse_send_rel(const uint8_t *report, size_t report_len) {
    if (report == NULL || report_len != PICO_HID_MOUSE_REL_REPORT_LEN) {
        return false;
    }
    if (!tud_hid_n_ready(1u)) {
        return false;
    }
    return tud_hid_n_report(1u, 0u, report, (uint16_t)report_len);
}

bool pico_hid_mouse_send_abs(const uint8_t *report, size_t report_len) {
    if (report == NULL || report_len != PICO_HID_MOUSE_ABS_REPORT_LEN) {
        return false;
    }
    if (!tud_hid_n_ready(2u)) {
        return false;
    }
    return tud_hid_n_report(2u, 0u, report, (uint16_t)report_len);
}

// レポート長で相対／絶対を振り分ける。
bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len) {
    return pico_hid_mouse_send_rel(report, report_len) ||
           pico_hid_mouse_send_abs(report, report_len);
}

bool pico_hid_mouse_send_release(void) {
    const uint8_t rel[PICO_HID_MOUSE_REL_REPORT_LEN] = {0u, 0u, 0u, 0u, 0u};
    return pico_hid_mouse_send_rel(rel, sizeof(rel));
}
