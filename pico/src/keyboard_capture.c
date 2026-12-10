#include "keyboard_capture.h"

#include <string.h>

void pico_keyboard_capture_init(pico_keyboard_capture_t *capture) {
    if (capture == NULL) {
        return;
    }

    memset(capture, 0, sizeof(*capture));
}

void pico_keyboard_capture_clear(pico_keyboard_capture_t *capture) {
    if (capture == NULL) {
        return;
    }
    capture->read_index = 0u;
    capture->write_index = 0u;
    capture->count = 0u;
    capture->head_recorded = false;
}

bool pico_keyboard_capture_push(
    pico_keyboard_capture_t *capture,
    uint64_t timestamp_us,
    const uint8_t *report,
    size_t report_len) {
    if (capture == NULL) {
        return false;
    }

    const pico_hid_report_kind_t kind =
        pico_hid_report_kind_from_len(report_len);
    if (report == NULL || kind == PICO_HID_REPORT_KIND_INVALID) {
        ++capture->stats.invalid;
        return false;
    }

    if (capture->count == PICO_KEYBOARD_CAPTURE_CAPACITY) {
        ++capture->stats.dropped;
        return false;
    }

    pico_keyboard_capture_event_t *event =
        &capture->events[capture->write_index];
    event->timestamp_us = timestamp_us;
    event->kind = kind;
    event->report_len = (uint8_t)report_len;
    // Zero the unused tail so a shorter mouse report can never expose bytes
    // left over from the previous keyboard event.
    memset(&event->report, 0, sizeof(event->report));
    memcpy(&event->report, report, report_len);

    capture->write_index =
        (capture->write_index + 1u) % PICO_KEYBOARD_CAPTURE_CAPACITY;
    ++capture->count;
    ++capture->stats.accepted;
    return true;
}

bool pico_keyboard_capture_pop(
    pico_keyboard_capture_t *capture,
    pico_keyboard_capture_event_t *event) {
    if (capture == NULL || event == NULL || capture->count == 0u) {
        return false;
    }

    *event = capture->events[capture->read_index];
    capture->read_index =
        (capture->read_index + 1u) % PICO_KEYBOARD_CAPTURE_CAPACITY;
    --capture->count;
    capture->head_recorded = false;
    return true;
}

bool pico_keyboard_capture_peek(
    const pico_keyboard_capture_t *capture,
    pico_keyboard_capture_event_t *event) {
    if (capture == NULL || event == NULL || capture->count == 0u) {
        return false;
    }

    *event = capture->events[capture->read_index];
    return true;
}

pico_keyboard_capture_stats_t pico_keyboard_capture_get_stats(
    const pico_keyboard_capture_t *capture) {
    if (capture == NULL) {
        const pico_keyboard_capture_stats_t empty = {0u, 0u, 0u};
        return empty;
    }

    return capture->stats;
}

bool pico_keyboard_capture_head_recorded(const pico_keyboard_capture_t *capture) {
    return capture != NULL && capture->count != 0u && capture->head_recorded;
}

void pico_keyboard_capture_mark_head_recorded(pico_keyboard_capture_t *capture) {
    if (capture == NULL || capture->count == 0u) {
        return;
    }
    capture->head_recorded = true;
}
