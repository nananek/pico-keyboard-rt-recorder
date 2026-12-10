#include "hid_mouse_host.h"

#include <stdio.h>
#include <string.h>

#include "tusb.h"

#include "hid_mouse_device.h"

static int failures;
static uint8_t fake_protocol;
static uint8_t selected_default_protocol;
static bool receive_result;
static uint32_t receive_calls;
static uint8_t last_receive_dev_addr;
static uint8_t last_receive_instance;
static uint64_t fake_timestamp_us;
static pico_mode_state_t mode;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,    \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

uint64_t time_us_64(void) {
    return fake_timestamp_us;
}

void tuh_hid_set_default_protocol(uint8_t protocol) {
    selected_default_protocol = protocol;
}

uint8_t tuh_hid_interface_protocol(uint8_t dev_addr, uint8_t instance) {
    (void)dev_addr;
    (void)instance;
    return fake_protocol;
}

bool tuh_hid_receive_report(uint8_t dev_addr, uint8_t instance) {
    ++receive_calls;
    last_receive_dev_addr = dev_addr;
    last_receive_instance = instance;
    return receive_result;
}

static void reset_fakes(pico_keyboard_capture_t *capture) {
    fake_protocol = HID_ITF_PROTOCOL_NONE;
    selected_default_protocol = HID_PROTOCOL_REPORT;
    receive_result = true;
    receive_calls = 0u;
    last_receive_dev_addr = 0u;
    last_receive_instance = 0u;
    fake_timestamp_us = 0u;
    pico_keyboard_capture_init(capture);
    pico_mode_state_init(&mode, NULL);
    pico_hid_mouse_host_init(capture, &mode);
}

static void test_boot_protocol_and_boot_mouse_mount(void) {
    pico_keyboard_capture_t capture;

    reset_fakes(&capture);
    CHECK(selected_default_protocol == HID_PROTOCOL_BOOT);
    CHECK(!pico_hid_mouse_host_is_mounted());

    // Not a mouse: the adapter declines so the keyboard adapter can decide.
    fake_protocol = HID_ITF_PROTOCOL_NONE;
    CHECK(!pico_hid_mouse_host_mount_cb(1u, 0u, NULL, 0u));
    CHECK(!pico_hid_mouse_host_is_mounted());
    CHECK(receive_calls == 0u);

    fake_protocol = HID_ITF_PROTOCOL_MOUSE;
    CHECK(pico_hid_mouse_host_mount_cb(1u, 1u, NULL, 0u));
    CHECK(pico_hid_mouse_host_is_mounted());
    CHECK(receive_calls == 1u);
    CHECK(last_receive_dev_addr == 1u);
    CHECK(last_receive_instance == 1u);

    static const uint8_t mouse_descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0xC0,
    };
    CHECK(pico_hid_mouse_host_mount_cb(2u, 0u, mouse_descriptor,
                                       sizeof(mouse_descriptor)));
    CHECK(pico_hid_mouse_host_get_stats().unsupported_mounts == 1u);
    CHECK(pico_hid_mouse_host_get_stats().mouse_mounts == 1u);
}

static void test_none_protocol_mouse_descriptor_recognition(void) {
    pico_keyboard_capture_t capture;

    reset_fakes(&capture);
    fake_protocol = HID_ITF_PROTOCOL_NONE;

    // A plain relative-mouse descriptor is recognized even without a boot
    // protocol declaration...
    static const uint8_t mouse_descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xC0,
    };
    CHECK(pico_hid_mouse_host_mount_cb(3u, 0u, mouse_descriptor,
                                       sizeof(mouse_descriptor)));
    CHECK(pico_hid_mouse_host_is_mounted());

    // ...but a report-ID device is refused: every input report would carry an
    // extra leading byte that the 5-byte output layout cannot represent.
    reset_fakes(&capture);
    fake_protocol = HID_ITF_PROTOCOL_NONE;
    static const uint8_t mouse_descriptor_with_report_id[] = {
        0x05, 0x01, 0x09, 0x02, 0x85, 0x01, 0xC0,
    };
    CHECK(!pico_hid_mouse_host_mount_cb(3u, 0u,
                                        mouse_descriptor_with_report_id,
                                        sizeof(mouse_descriptor_with_report_id)));
    CHECK(!pico_hid_mouse_host_is_mounted());

    // A keyboard descriptor under protocol none is not a mouse either.
    static const uint8_t keyboard_descriptor[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0,
    };
    CHECK(!pico_hid_mouse_host_mount_cb(3u, 0u, keyboard_descriptor,
                                        sizeof(keyboard_descriptor)));
}

static void test_boot_reports_are_normalized_to_the_output_layout(void) {
    pico_keyboard_capture_t capture;
    pico_keyboard_capture_event_t event;

    reset_fakes(&capture);
    fake_protocol = HID_ITF_PROTOCOL_MOUSE;
    CHECK(pico_hid_mouse_host_mount_cb(1u, 0u, NULL, 0u));

    // 3-byte boot mouse: buttons, dx, dy -> pan and wheel are zero-filled.
    const uint8_t boot_report[PICO_HID_MOUSE_BOOT_REPORT_LEN] = {
        0x01u, 0xFEu, 0x02u,
    };
    fake_timestamp_us = UINT64_C(0x0102030405060708);
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, boot_report, sizeof(boot_report)));
    CHECK(receive_calls == 2u);
    CHECK(pico_keyboard_capture_pop(&capture, &event));
    CHECK(event.timestamp_us == UINT64_C(0x0102030405060708));
    CHECK(event.kind == PICO_HID_REPORT_KIND_MOUSE_REL);
    CHECK(event.report_len == PICO_HID_MOUSE_REL_REPORT_LEN);
    const uint8_t expected_boot[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x01u, 0xFEu, 0x02u, 0x00u, 0x00u,
    };
    CHECK(memcmp(&event.report, expected_boot, sizeof(expected_boot)) == 0);

    // 4-byte boot mouse with a wheel keeps the wheel and zero-fills pan.
    const uint8_t wheel_report[PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN] = {
        0x02u, 0x7Fu, 0x80u, 0xFFu,
    };
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, wheel_report, sizeof(wheel_report)));
    CHECK(pico_keyboard_capture_pop(&capture, &event));
    const uint8_t expected_wheel[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x02u, 0x7Fu, 0x80u, 0xFFu, 0x00u,
    };
    CHECK(memcmp(&event.report, expected_wheel, sizeof(expected_wheel)) == 0);

    // A report already in the 5-byte output layout is passed through.
    const uint8_t full_report[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x04u, 0x01u, 0x02u, 0x03u, 0x04u,
    };
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, full_report, sizeof(full_report)));
    CHECK(pico_keyboard_capture_pop(&capture, &event));
    CHECK(memcmp(&event.report, full_report, sizeof(full_report)) == 0);

    // An unmappable length (here a keyboard-sized report on the mouse
    // interface) is rejected and counted, but reception is still re-armed.
    const uint8_t unsupported[PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {0u};
    const uint32_t calls_before = receive_calls;
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, unsupported, sizeof(unsupported)));
    CHECK(receive_calls == calls_before + 1u);
    CHECK(!pico_keyboard_capture_pop(&capture, &event));

    const pico_hid_mouse_host_stats_t stats =
        pico_hid_mouse_host_get_stats();
    CHECK(stats.report_callbacks == 4u);
    CHECK(stats.normalized_reports == 3u);
    CHECK(stats.invalid_reports == 1u);
}

static void test_mode_gate_and_foreign_instances(void) {
    pico_keyboard_capture_t capture;
    pico_keyboard_capture_event_t event;

    reset_fakes(&capture);
    fake_protocol = HID_ITF_PROTOCOL_MOUSE;
    CHECK(pico_hid_mouse_host_mount_cb(1u, 0u, NULL, 0u));

    // ARMED blocks physical input but must not stop reception: the adapter
    // still re-arms so input resumes immediately after returning to PASS.
    CHECK(pico_mode_state_handle_mode_set(&mode, PICO_UART_MODE_ARMED));
    const uint8_t report[PICO_HID_MOUSE_BOOT_REPORT_LEN] = {0x01u, 1u, 1u};
    const uint32_t calls_before = receive_calls;
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, report, sizeof(report)));
    CHECK(receive_calls == calls_before + 1u);
    CHECK(!pico_keyboard_capture_pop(&capture, &event));

    // A report for any other interface is not claimed by this adapter.
    CHECK(!pico_hid_mouse_host_report_received_cb(
        2u, 0u, report, sizeof(report)));
    CHECK(!pico_hid_mouse_host_report_received_cb(
        1u, 1u, report, sizeof(report)));

    CHECK(pico_mode_state_handle_mode_set(&mode, PICO_UART_MODE_PASS));
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, report, sizeof(report)));
    CHECK(pico_keyboard_capture_pop(&capture, &event));

    // Unmount disarms; a stale report afterwards is ignored without re-arming.
    pico_hid_mouse_host_umount_cb(1u, 0u);
    CHECK(!pico_hid_mouse_host_is_mounted());
    const uint32_t calls_after_umount = receive_calls;
    CHECK(!pico_hid_mouse_host_report_received_cb(
        1u, 0u, report, sizeof(report)));
    CHECK(receive_calls == calls_after_umount);
    CHECK(pico_hid_mouse_host_get_stats().mouse_unmounts == 1u);
}

static void test_receive_errors_are_counted(void) {
    pico_keyboard_capture_t capture;

    reset_fakes(&capture);
    fake_protocol = HID_ITF_PROTOCOL_MOUSE;
    receive_result = false;
    CHECK(pico_hid_mouse_host_mount_cb(1u, 0u, NULL, 0u));
    CHECK(pico_hid_mouse_host_is_mounted());
    CHECK(pico_hid_mouse_host_get_stats().receive_errors == 1u);

    const uint8_t report[PICO_HID_MOUSE_BOOT_REPORT_LEN] = {0u};
    CHECK(pico_hid_mouse_host_report_received_cb(
        1u, 0u, report, sizeof(report)));
    CHECK(pico_hid_mouse_host_get_stats().receive_errors == 2u);
}

int main(void) {
    test_boot_protocol_and_boot_mouse_mount();
    test_none_protocol_mouse_descriptor_recognition();
    test_boot_reports_are_normalized_to_the_output_layout();
    test_mode_gate_and_foreign_instances();
    test_receive_errors_are_counted();
    return failures == 0 ? 0 : 1;
}
