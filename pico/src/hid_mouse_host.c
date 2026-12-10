#include "hid_mouse_host.h"

#include <string.h>

#include "pico/time.h"
#include "tusb.h"

#include "hid_mouse_device.h"

typedef struct {
    pico_keyboard_capture_t *capture;
    pico_mode_state_t *mode;
    bool mounted;
    uint8_t dev_addr;
    uint8_t instance;
    pico_hid_mouse_host_stats_t stats;
} pico_hid_mouse_host_state_t;

static pico_hid_mouse_host_state_t host_state;

static void request_next_report(uint8_t dev_addr, uint8_t instance) {
    ++host_state.stats.receive_requests;
    if (!tuh_hid_receive_report(dev_addr, instance)) {
        ++host_state.stats.receive_errors;
    }
}

void pico_hid_mouse_host_init(
    pico_keyboard_capture_t *capture,
    pico_mode_state_t *mode) {
    memset(&host_state, 0, sizeof(host_state));
    host_state.capture = capture;
    host_state.mode = mode;

    // Same enumeration contract as the keyboard adapter: ask every
    // Boot-subclass HID interface for the fixed boot report, which makes a
    // mouse send the 3-byte (buttons, dx, dy) or 4-byte (+wheel) layout this
    // adapter normalizes instead of an arbitrary report-protocol layout.
    tuh_hid_set_default_protocol(HID_PROTOCOL_BOOT);
}

bool pico_hid_mouse_host_is_mounted(void) {
    return host_state.mounted;
}

pico_hid_mouse_host_stats_t pico_hid_mouse_host_get_stats(void) {
    return host_state.stats;
}

// Some mice (notably gaming devices) declare bInterfaceProtocol = none while
// still speaking a plain relative-mouse report. Accept those only when the
// report descriptor itself starts with Usage Page (Generic Desktop) /
// Usage (Mouse) and contains no Report ID item: a report ID would prepend a
// byte that the 5-byte output layout has no room for.
static bool report_descriptor_is_relative_mouse(
    const uint8_t *report_desc,
    uint16_t desc_len) {
    if (report_desc == NULL || desc_len < 4u) {
        return false;
    }
    for (uint16_t index = 0u; index < desc_len; ++index) {
        if (report_desc[index] == 0x85u) {  // Report ID
            return false;
        }
    }
    return report_desc[0] == 0x05u && report_desc[1] == 0x01u &&
           report_desc[2] == 0x09u && report_desc[3] == 0x02u;
}

bool pico_hid_mouse_host_mount_cb(
    uint8_t dev_addr,
    uint8_t instance,
    const uint8_t *report_desc,
    uint16_t desc_len) {
    const uint8_t protocol = tuh_hid_interface_protocol(dev_addr, instance);
    const bool is_mouse =
        protocol == HID_ITF_PROTOCOL_MOUSE ||
        (protocol == HID_ITF_PROTOCOL_NONE &&
         report_descriptor_is_relative_mouse(report_desc, desc_len));
    if (!is_mouse) {
        return false;
    }

    // Not initialized: leave the interface unclaimed so the keyboard adapter
    // keeps reporting it as an unsupported mount, exactly as before mouse
    // support existed.
    if (host_state.capture == NULL) {
        return false;
    }

    // One relative mouse, mirroring the keyboard adapter's single-device rule:
    // a second mouse is left unarmed rather than silently sharing capture
    // state with the first.
    if (host_state.mounted &&
        (host_state.dev_addr != dev_addr || host_state.instance != instance)) {
        ++host_state.stats.unsupported_mounts;
        return true;
    }

    host_state.mounted = true;
    host_state.dev_addr = dev_addr;
    host_state.instance = instance;
    ++host_state.stats.mouse_mounts;
    request_next_report(dev_addr, instance);
    return true;
}

void pico_hid_mouse_host_umount_cb(uint8_t dev_addr, uint8_t instance) {
    if (!host_state.mounted || host_state.dev_addr != dev_addr ||
        host_state.instance != instance) {
        return;
    }

    host_state.mounted = false;
    ++host_state.stats.mouse_unmounts;
}

// Normalizes a boot mouse report onto the 5-byte relative layout used on the
// wire and by the native HID output:
//   3 bytes (buttons, dx, dy)         -> buttons, dx, dy, 0, 0
//   4 bytes (buttons, dx, dy, wheel)  -> buttons, dx, dy, wheel, 0
//   5 bytes, already the output shape -> copied unchanged
static bool normalize_boot_mouse_report(
    const uint8_t *report,
    uint16_t report_len,
    uint8_t normalized[PICO_HID_MOUSE_REL_REPORT_LEN]) {
    switch (report_len) {
        case PICO_HID_MOUSE_BOOT_REPORT_LEN:
        case PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN:
            normalized[0] = report[0];
            normalized[1] = report[1];
            normalized[2] = report[2];
            normalized[3] = report_len == PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN
                ? report[3]
                : 0u;
            normalized[4] = 0u;
            return true;
        case PICO_HID_MOUSE_REL_REPORT_LEN:
            memcpy(normalized, report, PICO_HID_MOUSE_REL_REPORT_LEN);
            return true;
        default:
            return false;
    }
}

bool pico_hid_mouse_host_report_received_cb(
    uint8_t dev_addr,
    uint8_t instance,
    const uint8_t *report,
    uint16_t report_len) {
    if (!host_state.mounted || host_state.dev_addr != dev_addr ||
        host_state.instance != instance) {
        return false;
    }

    const uint64_t timestamp_us = time_us_64();
    ++host_state.stats.report_callbacks;

    uint8_t normalized[PICO_HID_MOUSE_REL_REPORT_LEN];
    if (report != NULL &&
        normalize_boot_mouse_report(report, report_len, normalized)) {
        ++host_state.stats.normalized_reports;
        if (host_state.mode == NULL ||
            pico_mode_state_accepts_physical(host_state.mode)) {
            pico_keyboard_capture_push(
                host_state.capture, timestamp_us, normalized,
                sizeof(normalized));
        }
    } else {
        ++host_state.stats.invalid_reports;
    }

    // Reception is re-armed even for a rejected report so one malformed
    // transfer cannot permanently stop the mouse.
    request_next_report(dev_addr, instance);
    return true;
}
