#include "playback_queue.h"

#include <string.h>

#include "hid_mouse_device.h"
#include "hid_report.h"

void pico_playback_queue_init(pico_playback_queue_t *queue) {
    if (queue == NULL) {
        return;
    }

    memset(queue, 0, sizeof(*queue));
}

void pico_playback_queue_clear(pico_playback_queue_t *queue) {
    if (queue == NULL) {
        return;
    }
    queue->read_index = 0u;
    queue->write_index = 0u;
    queue->count = 0u;
}

bool pico_playback_queue_push(
    pico_playback_queue_t *queue,
    uint64_t offset_us,
    const uint8_t *report,
    size_t report_len) {
    if (queue == NULL || report == NULL) {
        return false;
    }

    // A 4-byte boot-mouse report (buttons, dx, dy, wheel) has no pan byte, so
    // pad it into the 5-byte relative layout the HID output descriptor uses.
    // This is the only length the queue normalizes; everything else is stored
    // verbatim so keyboard and absolute-mouse events keep their exact wire
    // shape.
    uint8_t padded_rel_mouse[PICO_HID_MOUSE_REL_REPORT_LEN] = {0u};
    if (report_len == PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN) {
        memcpy(padded_rel_mouse, report, report_len);
        report = padded_rel_mouse;
        report_len = PICO_HID_MOUSE_REL_REPORT_LEN;
    } else if (pico_hid_report_kind_from_len(report_len) ==
               PICO_HID_REPORT_KIND_INVALID) {
        return false;
    }

    if (queue->count == PICO_PLAYBACK_QUEUE_CAPACITY) {
        return false;
    }

    pico_playback_queue_event_t *event = &queue->events[queue->write_index];
    event->offset_us = offset_us;
    event->report_len = (uint8_t)report_len;
    memset(&event->report, 0, sizeof(event->report));
    memcpy(&event->report, report, report_len);

    queue->write_index =
        (queue->write_index + 1u) % PICO_PLAYBACK_QUEUE_CAPACITY;
    ++queue->count;
    return true;
}

bool pico_playback_queue_pop(
    pico_playback_queue_t *queue,
    pico_playback_queue_event_t *event) {
    if (queue == NULL || event == NULL || queue->count == 0u) {
        return false;
    }

    *event = queue->events[queue->read_index];
    queue->read_index = (queue->read_index + 1u) % PICO_PLAYBACK_QUEUE_CAPACITY;
    --queue->count;
    return true;
}

bool pico_playback_queue_peek(
    const pico_playback_queue_t *queue,
    pico_playback_queue_event_t *event) {
    if (queue == NULL || event == NULL || queue->count == 0u) {
        return false;
    }

    *event = queue->events[queue->read_index];
    return true;
}

size_t pico_playback_queue_count(const pico_playback_queue_t *queue) {
    return queue == NULL ? 0u : queue->count;
}

size_t pico_playback_queue_free_capacity(const pico_playback_queue_t *queue) {
    return queue == NULL ? 0u : PICO_PLAYBACK_QUEUE_CAPACITY - queue->count;
}
