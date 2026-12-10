// Device-layer guard: the firmware submits a HID report only when a caller
// asks for one. Nothing inside hid_keyboard_device.c may resubmit the last
// report on its own (no keepalive, no idle-rate repeat, no retry inside the
// adapter) -- a held key is one report until the release event is dispatched.
//
// This matters because a held key legitimately looks like repetition on the
// host: Linux's input layer emits EV_KEY value=2 every REP_PERIOD (~33 ms)
// while the key is down, without any new HID report arriving. Reproducing
// that at the USB level would be wrong twice over (the host filters the
// duplicate report anyway, and it would double-send on hosts that do not).

#include <stdio.h>
#include <string.h>

#include "hid_boot_keyboard.h"
#include "hid_keyboard_device.h"
#include "tusb.h"

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,     \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

/* ---- TinyUSB device HID fake ---- */

static bool endpoint_ready;
static unsigned report_calls;
static unsigned send_reports_while_busy;
static uint8_t last_report_id;
static uint8_t last_report[32];
static uint16_t last_report_len;

bool tud_hid_ready(void) {
    return endpoint_ready;
}

bool tud_hid_report(uint8_t report_id, const void *report, uint16_t len) {
    ++report_calls;
    if (!endpoint_ready) {
        ++send_reports_while_busy;
        return false;
    }
    last_report_id = report_id;
    last_report_len = len;
    memset(last_report, 0, sizeof(last_report));
    if (len <= sizeof(last_report)) {
        memcpy(last_report, report, len);
    }
    return true;
}

static void reset_fake(void) {
    endpoint_ready = false;
    report_calls = 0u;
    send_reports_while_busy = 0u;
    last_report_id = 0xFFu;
    last_report_len = 0u;
    memset(last_report, 0, sizeof(last_report));
}

int main(void) {
    pico_hid_boot_keyboard_report_t press;
    pico_hid_boot_keyboard_make_key_press(&press, 0u, 0x07u);  // KEY_D

    // Busy endpoint: the adapter must not touch the endpoint at all and must
    // report the failure so the caller (scheduler or physical dispatch) owns
    // the retry. A retry issued from inside here would double-send.
    reset_fake();
    CHECK(!pico_hid_keyboard_send_boot_report(&press));
    CHECK(report_calls == 0u);

    // Wrong length is rejected before reaching TinyUSB.
    CHECK(!pico_hid_keyboard_send_report((const uint8_t *)&press, 7u));
    CHECK(!pico_hid_keyboard_send_report(NULL, PICO_HID_BOOT_KEYBOARD_REPORT_LEN));
    CHECK(report_calls == 0u);

    // Ready endpoint: exactly one 8-byte, report-ID-0 transmission per call.
    reset_fake();
    endpoint_ready = true;
    CHECK(pico_hid_keyboard_send_boot_report(&press));
    CHECK(report_calls == 1u);
    CHECK(last_report_id == 0u);
    CHECK(last_report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(memcmp(last_report, &press, PICO_HID_BOOT_KEYBOARD_REPORT_LEN) == 0);
    CHECK(send_reports_while_busy == 0u);

    // Nothing is queued up inside the adapter for a later "repeat": after the
    // call returns, the module holds no pending report, so simply existing
    // (or being polled) cannot transmit again.
    endpoint_ready = true;
    CHECK(report_calls == 1u);

    // A hold is exactly this: one call for the press, and one for the release
    // whenever the caller decides. Two calls, two reports, nothing more.
    CHECK(pico_hid_keyboard_send_all_keys_release());
    CHECK(report_calls == 2u);
    CHECK(last_report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    const pico_hid_boot_keyboard_report_t zero_report = {0};
    CHECK(memcmp(last_report, &zero_report, sizeof(zero_report)) == 0);
    CHECK(report_calls == 2u);

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    return 0;
}
