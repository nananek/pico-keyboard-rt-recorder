#include "hid_mouse_device.h"

#include "tusb.h"

// インスタンス 1 がマウス（0 はブートキーボード）。レポート ID は使わない。
bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len) {
    if (report == NULL || report_len != PICO_HID_MOUSE_REPORT_LEN) {
        return false;
    }
    if (!tud_hid_n_ready(1u)) {
        return false;
    }
    return tud_hid_n_report(1u, 0u, report, (uint16_t)report_len);
}

bool pico_hid_mouse_send_release(void) {
    const uint8_t release[PICO_HID_MOUSE_REPORT_LEN] = {0u, 0u, 0u, 0u};
    return pico_hid_mouse_send_report(release, sizeof(release));
}
