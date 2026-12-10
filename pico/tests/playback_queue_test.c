#include "playback_queue.h"

#include <stdio.h>
#include <string.h>

#include "hid_mouse_device.h"

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                    #condition);                                               \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

static void test_preserves_offset_and_report(void) {
    pico_playback_queue_t queue;
    const uint8_t report[PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {
        0x02u, 0x00u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u, 0x09u,
    };
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);
    CHECK(pico_playback_queue_push(
        &queue, UINT64_C(0x123456789abcdef0), report, sizeof(report)));
    CHECK(pico_playback_queue_peek(&queue, &event));
    CHECK(event.offset_us == UINT64_C(0x123456789abcdef0));
    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.offset_us == UINT64_C(0x123456789abcdef0));
    CHECK(event.report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(memcmp(&event.report, report, sizeof(report)) == 0);
    CHECK(!pico_playback_queue_pop(&queue, &event));
}

static void test_rejects_invalid_input_without_partial_event(void) {
    pico_playback_queue_t queue;
    const uint8_t report[PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {0u};
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);
    CHECK(!pico_playback_queue_push(
        &queue, 1u, NULL, PICO_HID_BOOT_KEYBOARD_REPORT_LEN));
    CHECK(!pico_playback_queue_push(
        &queue, 2u, report, PICO_HID_BOOT_KEYBOARD_REPORT_LEN - 1u));
    CHECK(!pico_playback_queue_push(
        &queue, 3u, report, PICO_HID_BOOT_KEYBOARD_REPORT_LEN + 1u));
    CHECK(!pico_playback_queue_pop(&queue, &event));
    CHECK(pico_playback_queue_count(&queue) == 0u);
    CHECK(pico_playback_queue_free_capacity(&queue) ==
          PICO_PLAYBACK_QUEUE_CAPACITY);
}

static void test_bounded_fifo_order_and_capacity_accounting(void) {
    pico_playback_queue_t queue;
    uint8_t report[PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {0u};
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);
    for (size_t index = 0u; index < PICO_PLAYBACK_QUEUE_CAPACITY; ++index) {
        report[2] = (uint8_t)index;
        CHECK(pico_playback_queue_push(
            &queue, (uint64_t)index, report, sizeof(report)));
        CHECK(pico_playback_queue_count(&queue) == index + 1u);
        CHECK(pico_playback_queue_free_capacity(&queue) ==
              PICO_PLAYBACK_QUEUE_CAPACITY - (index + 1u));
    }
    CHECK(!pico_playback_queue_push(&queue, 999u, report, sizeof(report)));
    CHECK(pico_playback_queue_count(&queue) == PICO_PLAYBACK_QUEUE_CAPACITY);
    CHECK(pico_playback_queue_free_capacity(&queue) == 0u);

    for (size_t index = 0u; index < PICO_PLAYBACK_QUEUE_CAPACITY; ++index) {
        CHECK(pico_playback_queue_pop(&queue, &event));
        CHECK(event.offset_us == (uint64_t)index);
        CHECK(event.report.keycode[0] == (uint8_t)index);
    }
    CHECK(pico_playback_queue_count(&queue) == 0u);
    CHECK(pico_playback_queue_free_capacity(&queue) ==
          PICO_PLAYBACK_QUEUE_CAPACITY);
}

static void test_clear_discards_queued_events(void) {
    pico_playback_queue_t queue;
    const uint8_t report[PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {0u};
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);
    CHECK(pico_playback_queue_push(&queue, 1u, report, sizeof(report)));
    CHECK(pico_playback_queue_push(&queue, 2u, report, sizeof(report)));
    pico_playback_queue_clear(&queue);
    CHECK(pico_playback_queue_count(&queue) == 0u);
    CHECK(!pico_playback_queue_peek(&queue, &event));
    CHECK(!pico_playback_queue_pop(&queue, &event));

    // The ring must be reusable from a clean slate after clearing.
    CHECK(pico_playback_queue_push(&queue, 3u, report, sizeof(report)));
    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.offset_us == 3u);
}

static void test_mouse_reports_and_boot_form_padding(void) {
    pico_playback_queue_t queue;
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);

    // 4-byte boot-mouse (buttons, dx, dy, wheel) is padded to the 5-byte
    // relative layout so playback always targets the right descriptor.
    const uint8_t boot[PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN] = {
        0x02u, 0x10u, 0xF0u, 0xFFu,
    };
    CHECK(pico_playback_queue_push(&queue, 10u, boot, sizeof(boot)));
    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_REL_REPORT_LEN);
    const uint8_t expected[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x02u, 0x10u, 0xF0u, 0xFFu, 0x00u,
    };
    CHECK(memcmp(&event.report, expected, sizeof(expected)) == 0);

    // 5- and 6-byte mouse reports are stored verbatim.
    const uint8_t relative[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x01u, 0x01u, 0x02u, 0x03u, 0x04u,
    };
    const uint8_t absolute[PICO_HID_MOUSE_ABS_REPORT_LEN] = {
        0x02u, 0x34u, 0x12u, 0x78u, 0x56u, 0xFFu,
    };
    CHECK(pico_playback_queue_push(&queue, 20u, relative, sizeof(relative)));
    CHECK(pico_playback_queue_push(&queue, 30u, absolute, sizeof(absolute)));
    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_REL_REPORT_LEN);
    CHECK(memcmp(&event.report, relative, sizeof(relative)) == 0);
    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_ABS_REPORT_LEN);
    CHECK(memcmp(&event.report, absolute, sizeof(absolute)) == 0);

    // The bare 3-byte boot mouse form is not accepted on the wire.
    const uint8_t boot_no_wheel[PICO_HID_MOUSE_BOOT_REPORT_LEN] = {
        0x01u, 0x02u, 0x03u,
    };
    CHECK(!pico_playback_queue_push(
        &queue, 40u, boot_no_wheel, sizeof(boot_no_wheel)));
    CHECK(pico_playback_queue_count(&queue) == 0u);
}

int main(void) {
    test_preserves_offset_and_report();
    test_rejects_invalid_input_without_partial_event();
    test_mouse_reports_and_boot_form_padding();
    test_bounded_fifo_order_and_capacity_accounting();
    test_clear_discards_queued_events();
    return failures == 0 ? 0 : 1;
}
