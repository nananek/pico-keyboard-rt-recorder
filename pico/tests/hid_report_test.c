#include "hid_report.h"

#include "hid_boot_keyboard.h"
#include "hid_mouse_device.h"

#include <stdio.h>

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,    \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

int main(void) {
    CHECK(pico_hid_report_kind_from_len(PICO_HID_BOOT_KEYBOARD_REPORT_LEN) ==
          PICO_HID_REPORT_KIND_KEYBOARD);
    CHECK(pico_hid_report_kind_from_len(PICO_HID_MOUSE_REL_REPORT_LEN) ==
          PICO_HID_REPORT_KIND_MOUSE_REL);
    CHECK(pico_hid_report_kind_from_len(PICO_HID_MOUSE_ABS_REPORT_LEN) ==
          PICO_HID_REPORT_KIND_MOUSE_ABS);

    // Boot-mouse wire lengths are normalized by the input adapters before this
    // point, and 0/1/7/9 are not part of any supported layout.
    CHECK(pico_hid_report_kind_from_len(PICO_HID_MOUSE_BOOT_REPORT_LEN) ==
          PICO_HID_REPORT_KIND_INVALID);
    CHECK(pico_hid_report_kind_from_len(
              PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN) ==
          PICO_HID_REPORT_KIND_INVALID);
    CHECK(pico_hid_report_kind_from_len(0u) == PICO_HID_REPORT_KIND_INVALID);
    CHECK(pico_hid_report_kind_from_len(7u) == PICO_HID_REPORT_KIND_INVALID);
    CHECK(pico_hid_report_kind_from_len(9u) == PICO_HID_REPORT_KIND_INVALID);

    return failures == 0 ? 0 : 1;
}
