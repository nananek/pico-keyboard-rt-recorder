#include "hid_report.h"

#include "hid_boot_keyboard.h"
#include "hid_mouse_device.h"

pico_hid_report_kind_t pico_hid_report_kind_from_len(size_t report_len) {
    if (report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN) {
        return PICO_HID_REPORT_KIND_KEYBOARD;
    }
    if (report_len == PICO_HID_MOUSE_REL_REPORT_LEN) {
        return PICO_HID_REPORT_KIND_MOUSE_REL;
    }
    if (report_len == PICO_HID_MOUSE_ABS_REPORT_LEN) {
        return PICO_HID_REPORT_KIND_MOUSE_ABS;
    }
    return PICO_HID_REPORT_KIND_INVALID;
}
