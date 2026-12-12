// Mixed report-length verification: a single playback timeline that carries
// Boot Keyboard (8-byte), relative mouse (5-byte) and absolute mouse (6-byte)
// reports must start, dispatch every report to the interface its length
// selects, and finish. The real-device symptom this covers is a timeline that
// never reaches PLAY_STARTED at all, or never reaches PLAY_FINISHED, as soon
// as a mouse report shares the timeline with keyboard reports.
//
// Three layers are exercised, all against production sources:
//   1. pico_playback_queue_* -- mixed lengths survive push/pop and the ring
//      wrap without a length-specific short circuit.
//   2. pico_playback_scheduler_* -- a mixed timeline drains to FINISHED, both
//      fully prebuffered (Zero PlaybackSession / tools/rtlink.py play()) and
//      streamed while PLAYING.
//   3. uart_protocol + uart_transport + mode_state wired exactly like
//      src/main.c -- QUEUE_CLEAR / QUEUE_EVENT x N / QUEUE_END / PLAY_START
//      over the real frame codec, one BUFFER_STATUS ack per event, then the
//      full PLAY_STARTED .. PLAY_FINISHED frame sequence.
//
// The harness in section 3 duplicates main.c's dispatch arms on purpose: it is
// the only way to see a wire-level rejection (which enters ERROR and makes
// PLAY_START answer with MODE_CHANGED only, never PLAY_STARTED) from a host
// test, since main.c itself links TinyUSB.

#include "playback_scheduler.h"

#include <stdio.h>
#include <string.h>

#include "hid_boot_keyboard.h"
#include "hid_mouse_device.h"
#include "hid_report.h"
#include "mode_state.h"
#include "playback_queue.h"
#include "uart_protocol.h"
#include "uart_transport.h"

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,    \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

/* ---- pico/time.h alarm API fake ----
 *
 * Same shape as playback_scheduler_test.c: one outstanding playback alarm plus
 * a test-only fire_fake_alarm_if_due() that simulates the timer IRQ.
 */
static uint64_t fake_timestamp_us;
static int32_t next_alarm_id;
static bool fake_alarm_pending;
static alarm_id_t fake_alarm_id;
static uint64_t fake_alarm_deadline_us;
static alarm_callback_t fake_alarm_callback;
static void *fake_alarm_user_data;

uint64_t time_us_64(void) {
    return fake_timestamp_us;
}

absolute_time_t from_us_since_boot(uint64_t us_since_boot) {
    absolute_time_t t;
    t._private_us_since_boot = us_since_boot;
    return t;
}

alarm_id_t add_alarm_at(
    absolute_time_t time,
    alarm_callback_t callback,
    void *user_data,
    bool fire_if_past) {
    ++next_alarm_id;
    fake_alarm_pending = true;
    fake_alarm_id = next_alarm_id;
    fake_alarm_deadline_us = time._private_us_since_boot;
    fake_alarm_callback = callback;
    fake_alarm_user_data = user_data;
    if (fire_if_past && fake_timestamp_us >= fake_alarm_deadline_us) {
        fake_alarm_pending = false;
        (void)callback(fake_alarm_id, user_data);
    }
    return fake_alarm_id;
}

bool cancel_alarm(alarm_id_t id) {
    if (fake_alarm_pending && fake_alarm_id == id) {
        fake_alarm_pending = false;
        return true;
    }
    return false;
}

static void fire_fake_alarm_if_due(void) {
    if (fake_alarm_pending && fake_timestamp_us >= fake_alarm_deadline_us) {
        fake_alarm_pending = false;
        (void)fake_alarm_callback(fake_alarm_id, fake_alarm_user_data);
    }
}

/* ---- send_report fake: records (length, bytes) in dispatch order ---- */

enum { MAX_SENT_REPORTS = 64 };

typedef struct {
    size_t len;
    uint8_t bytes[PICO_HID_BOOT_KEYBOARD_REPORT_LEN];
} sent_report_t;

static sent_report_t sent_reports[MAX_SENT_REPORTS];
static size_t sent_count;
static uint32_t send_calls;
static bool send_ready;
// One-shot simulated busy endpoint: the first send with this exact length
// fails and must be retried without being popped (ORDER of a mixed timeline
// must survive a mouse endpoint that is momentarily not ready).
static size_t busy_once_len;
static bool busy_once_pending;

static bool fake_send_report(
    void *user,
    const uint8_t *report,
    size_t report_len) {
    (void)user;
    ++send_calls;
    if (busy_once_pending && report_len == busy_once_len) {
        busy_once_pending = false;
        return false;
    }
    if (!send_ready) {
        return false;
    }
    if (sent_count < MAX_SENT_REPORTS) {
        sent_report_t *record = &sent_reports[sent_count];
        record->len = report_len;
        memset(record->bytes, 0, sizeof(record->bytes));
        memcpy(record->bytes, report,
               report_len < sizeof(record->bytes) ? report_len
                                                  : sizeof(record->bytes));
    }
    ++sent_count;
    return true;
}

/* ---- scheduler callback fakes ---- */

static uint32_t complete_calls;
static uint8_t last_reason;
static pico_playback_scheduler_metrics_t last_metrics;
static uint32_t underrun_calls;
static uint32_t buffer_available_calls;

static void reset_all(void) {
    fake_timestamp_us = 0u;
    next_alarm_id = 0;
    fake_alarm_pending = false;
    fake_alarm_id = 0;
    fake_alarm_deadline_us = 0u;
    fake_alarm_callback = NULL;
    fake_alarm_user_data = NULL;

    memset(sent_reports, 0, sizeof(sent_reports));
    sent_count = 0u;
    send_calls = 0u;
    send_ready = false;
    busy_once_len = 0u;
    busy_once_pending = false;

    complete_calls = 0u;
    last_reason = 0u;
    memset(&last_metrics, 0, sizeof(last_metrics));
    underrun_calls = 0u;
    buffer_available_calls = 0u;
}

/* ---- report constructors (wire layouts from hid_mouse_device.h) ---- */

typedef struct {
    size_t len;
    uint8_t bytes[PICO_HID_BOOT_KEYBOARD_REPORT_LEN];
} report_t;

static report_t make_rel(uint8_t dx, uint8_t dy) {
    const report_t report = {
        .len = PICO_HID_MOUSE_REL_REPORT_LEN,
        .bytes = {0x00u, dx, dy, 0x00u, 0x00u, 0u, 0u, 0u},
    };
    return report;
}

static report_t make_abs(uint16_t x, uint16_t y) {
    const report_t report = {
        .len = PICO_HID_MOUSE_ABS_REPORT_LEN,
        .bytes = {0x00u, (uint8_t)(x & 0xFFu), (uint8_t)(x >> 8),
                  (uint8_t)(y & 0xFFu), (uint8_t)(y >> 8), 0x00u, 0u, 0u},
    };
    return report;
}

static report_t make_key(uint8_t key_usage) {
    const report_t report = {
        .len = PICO_HID_BOOT_KEYBOARD_REPORT_LEN,
        .bytes = {0x00u, 0x00u, key_usage, 0u, 0u, 0u, 0u, 0u},
    };
    return report;
}

/* ---- 1. queue layer ---- */

static void test_mixed_lengths_survive_the_ring_wrap(void) {
    pico_playback_queue_t queue;
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);

    // Advance both indices near the end of the ring first, so the interesting
    // mixed-length push/pop sequence below wraps write_index and read_index.
    const report_t key = make_key(PICO_HID_USAGE_KEY_A);
    for (uint32_t i = 0u; i < 300u; ++i) {
        CHECK(pico_playback_queue_push(&queue, UINT64_C(0xFFFFFFFF) - i,
                                      key.bytes, key.len));
    }
    for (uint32_t i = 0u; i < 300u; ++i) {
        CHECK(pico_playback_queue_pop(&queue, &event));
    }
    CHECK(pico_playback_queue_count(&queue) == 0u);
    CHECK(pico_playback_queue_free_capacity(&queue) ==
          PICO_PLAYBACK_QUEUE_CAPACITY);

    // 300 more events: index 300..511 then 0..87, so every pop crosses the
    // wrap point.
    for (uint32_t i = 0u; i < 300u; ++i) {
        const report_t report = (i % 3u) == 0u
            ? make_key(PICO_HID_USAGE_KEY_A)
            : ((i % 3u) == 1u ? make_rel((uint8_t)i, 0xF0u)
                              : make_abs((uint16_t)i, 0x0123u));
        CHECK(pico_playback_queue_push(&queue, (uint64_t)i, report.bytes,
                                      report.len));
        CHECK(pico_playback_queue_count(&queue) == i + 1u);
        CHECK(pico_playback_queue_free_capacity(&queue) ==
              PICO_PLAYBACK_QUEUE_CAPACITY - (i + 1u));
    }
    CHECK(pico_playback_queue_count(&queue) == 300u);

    for (uint32_t i = 0u; i < 300u; ++i) {
        report_t expected = make_key(PICO_HID_USAGE_KEY_A);
        if ((i % 3u) == 1u) {
            expected = make_rel((uint8_t)i, 0xF0u);
        } else if ((i % 3u) == 2u) {
            expected = make_abs((uint16_t)i, 0x0123u);
        }
        CHECK(pico_playback_queue_pop(&queue, &event));
        CHECK(event.offset_us == (uint64_t)i);
        CHECK(event.report_len == expected.len);
        CHECK(memcmp(&event.report, expected.bytes, expected.len) == 0);
    }
    CHECK(pico_playback_queue_count(&queue) == 0u);
}

// A 4-byte boot-mouse report is padded to 5; 5/6/8 bytes are stored verbatim.
// Mixing all four forms in one queue must not reorder or resize any of them.
static void test_mixed_lengths_are_not_normalized_across_kinds(void) {
    pico_playback_queue_t queue;
    pico_playback_queue_event_t event;

    pico_playback_queue_init(&queue);

    const uint8_t boot_wheel[PICO_HID_MOUSE_BOOT_WHEEL_REPORT_LEN] = {
        0x01u, 0x05u, 0xFBu, 0x02u,
    };
    const report_t rel = make_rel(0x10u, 0x20u);
    const report_t abs = make_abs(0x1234u, 0x5678u);
    const report_t key = make_key(PICO_HID_USAGE_KEY_A);

    CHECK(pico_playback_queue_push(&queue, 10u, boot_wheel, sizeof(boot_wheel)));
    CHECK(pico_playback_queue_push(&queue, 20u, rel.bytes, rel.len));
    CHECK(pico_playback_queue_push(&queue, 30u, abs.bytes, abs.len));
    CHECK(pico_playback_queue_push(&queue, 40u, key.bytes, key.len));

    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_REL_REPORT_LEN);
    const uint8_t padded[PICO_HID_MOUSE_REL_REPORT_LEN] = {
        0x01u, 0x05u, 0xFBu, 0x02u, 0x00u,
    };
    CHECK(memcmp(&event.report, padded, sizeof(padded)) == 0);

    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_REL_REPORT_LEN);
    CHECK(memcmp(&event.report, rel.bytes, rel.len) == 0);

    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_MOUSE_ABS_REPORT_LEN);
    CHECK(memcmp(&event.report, abs.bytes, abs.len) == 0);
    // A 6-byte report must not leave the previous keyboard tail behind.
    CHECK(event.report.keycode[4] == 0u && event.report.keycode[5] == 0u);

    CHECK(pico_playback_queue_pop(&queue, &event));
    CHECK(event.report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(memcmp(&event.report, key.bytes, key.len) == 0);
}

/* ---- 2. scheduler layer ---- */

static void count_completion(
    void *user,
    uint8_t reason,
    const pico_playback_scheduler_metrics_t *metrics) {
    (void)user;
    ++complete_calls;
    last_reason = reason;
    last_metrics = *metrics;
}

static void count_underrun(
    void *user,
    uint64_t elapsed_offset_us,
    uint16_t free_capacity) {
    (void)user;
    (void)elapsed_offset_us;
    (void)free_capacity;
    ++underrun_calls;
}

static void count_buffer_available(void *user) {
    (void)user;
    ++buffer_available_calls;
}

static void init_counting_scheduler(
    pico_playback_scheduler_t *scheduler,
    pico_playback_queue_t *queue) {
    const pico_playback_scheduler_callbacks_t callbacks = {
        .send_report = fake_send_report,
        .on_complete = count_completion,
        .on_underrun = count_underrun,
        .on_buffer_available = count_buffer_available,
        .user = NULL,
    };
    pico_playback_scheduler_init(scheduler, queue, &callbacks);
}

static void check_mixed_timeline_dispatched(void) {
    const report_t rel = make_rel(0x28u, 0xF6u);
    const report_t key_press = make_key(PICO_HID_USAGE_KEY_A);
    const report_t abs = make_abs(0x1000u, 0x2000u);
    const report_t key_release = make_key(0u);

    CHECK(sent_count == 4u);
    if (sent_count != 4u) {
        return;
    }
    CHECK(sent_reports[0].len == PICO_HID_MOUSE_REL_REPORT_LEN);
    CHECK(memcmp(sent_reports[0].bytes, rel.bytes, rel.len) == 0);
    CHECK(sent_reports[1].len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(memcmp(sent_reports[1].bytes, key_press.bytes, key_press.len) == 0);
    CHECK(sent_reports[2].len == PICO_HID_MOUSE_ABS_REPORT_LEN);
    CHECK(memcmp(sent_reports[2].bytes, abs.bytes, abs.len) == 0);
    CHECK(sent_reports[3].len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(memcmp(sent_reports[3].bytes, key_release.bytes, key_release.len) == 0);
}

// Fully prebuffered run: every event (5/8/6/8) is queued during ARMED, then
// QUEUE_END, then PLAY_START -- exactly the Zero PlaybackSession.start() /
// tools/rtlink.py play() ordering.
static void test_prebuffered_mixed_timeline_finishes(void) {
    pico_playback_queue_t queue;
    pico_playback_scheduler_t scheduler;

    reset_all();
    send_ready = true;
    pico_playback_queue_init(&queue);
    const report_t rel = make_rel(0x28u, 0xF6u);
    const report_t key_press = make_key(PICO_HID_USAGE_KEY_A);
    const report_t abs = make_abs(0x1000u, 0x2000u);
    const report_t key_release = make_key(0u);
    CHECK(pico_playback_queue_push(&queue, 0u, rel.bytes, rel.len));
    CHECK(pico_playback_queue_push(&queue, 50000u, key_press.bytes,
                                  key_press.len));
    CHECK(pico_playback_queue_push(&queue, 80000u, abs.bytes, abs.len));
    CHECK(pico_playback_queue_push(&queue, 100000u, key_release.bytes,
                                  key_release.len));
    init_counting_scheduler(&scheduler, &queue);
    pico_playback_scheduler_mark_sequence_ended(&scheduler);

    const uint64_t epoch = 1000000u;
    fake_timestamp_us = epoch;
    pico_playback_scheduler_start(&scheduler, epoch);
    CHECK(pico_playback_scheduler_is_running(&scheduler));

    // 1 ms busy-poll steps, like the PLAYING main loop, until well past the
    // last deadline.
    for (uint32_t ms = 0u; ms <= 120u; ++ms) {
        fire_fake_alarm_if_due();
        pico_playback_scheduler_task(&scheduler);
        fake_timestamp_us += 1000u;
    }

    CHECK(complete_calls == 1u && last_reason == PICO_UART_REASON_FINISHED);
    CHECK(last_metrics.dispatched_count == 4u);
    CHECK(last_metrics.underrun_count == 0u);
    // Nothing stalled: every dispatch stayed inside one polling step.
    CHECK(last_metrics.max_lateness_us < 1000);
    CHECK(!pico_playback_scheduler_is_running(&scheduler));
    check_mixed_timeline_dispatched();
    CHECK(underrun_calls == 0u);
}

// The same timeline with the mouse endpoint momentarily busy on its first
// report: the 5-byte head event must be retried in place, not skipped, and
// the run must still finish in order.
static void test_mixed_timeline_retries_busy_mouse_head(void) {
    pico_playback_queue_t queue;
    pico_playback_scheduler_t scheduler;

    reset_all();
    send_ready = true;
    busy_once_len = PICO_HID_MOUSE_REL_REPORT_LEN;
    busy_once_pending = true;
    pico_playback_queue_init(&queue);
    const report_t rel = make_rel(0x28u, 0xF6u);
    const report_t key_press = make_key(PICO_HID_USAGE_KEY_A);
    const report_t abs = make_abs(0x1000u, 0x2000u);
    const report_t key_release = make_key(0u);
    CHECK(pico_playback_queue_push(&queue, 0u, rel.bytes, rel.len));
    CHECK(pico_playback_queue_push(&queue, 50000u, key_press.bytes,
                                  key_press.len));
    CHECK(pico_playback_queue_push(&queue, 80000u, abs.bytes, abs.len));
    CHECK(pico_playback_queue_push(&queue, 100000u, key_release.bytes,
                                  key_release.len));
    init_counting_scheduler(&scheduler, &queue);
    pico_playback_scheduler_mark_sequence_ended(&scheduler);

    const uint64_t epoch = 2000000u;
    fake_timestamp_us = epoch;
    pico_playback_scheduler_start(&scheduler, epoch);

    for (uint32_t ms = 0u; ms <= 120u; ++ms) {
        fire_fake_alarm_if_due();
        pico_playback_scheduler_task(&scheduler);
        fake_timestamp_us += 1000u;
    }

    CHECK(complete_calls == 1u && last_reason == PICO_UART_REASON_FINISHED);
    CHECK(last_metrics.dispatched_count == 4u);
    CHECK(pico_playback_queue_count(&queue) == 0u);
    check_mixed_timeline_dispatched();
}

// Streamed run: only the 5-byte mouse event is queued at PLAY_START, the
// remaining events arrive while PLAYING (one at a time, as Zero's credit
// feeder and rtlink.py send them), and QUEUE_END closes the sequence late.
static void test_streamed_mixed_timeline_finishes(void) {
    pico_playback_queue_t queue;
    pico_playback_scheduler_t scheduler;

    reset_all();
    send_ready = true;
    pico_playback_queue_init(&queue);
    const report_t rel = make_rel(0x28u, 0xF6u);
    const report_t key_press = make_key(PICO_HID_USAGE_KEY_A);
    const report_t abs = make_abs(0x1000u, 0x2000u);
    const report_t key_release = make_key(0u);
    CHECK(pico_playback_queue_push(&queue, 0u, rel.bytes, rel.len));
    init_counting_scheduler(&scheduler, &queue);

    const uint64_t epoch = 3000000u;
    fake_timestamp_us = epoch;
    pico_playback_scheduler_start(&scheduler, epoch);

    fire_fake_alarm_if_due();
    pico_playback_scheduler_task(&scheduler);
    CHECK(sent_count == 1u && sent_reports[0].len == rel.len);
    CHECK(underrun_calls == 1u);
    CHECK(complete_calls == 0u);

    // Refill during PLAYING at the moments the feeder would.
    fake_timestamp_us = epoch + 20000u;
    CHECK(pico_playback_queue_push(&queue, 50000u, key_press.bytes,
                                  key_press.len));
    fire_fake_alarm_if_due();
    pico_playback_scheduler_task(&scheduler);

    fake_timestamp_us = epoch + 60000u;
    CHECK(pico_playback_queue_push(&queue, 80000u, abs.bytes, abs.len));
    fire_fake_alarm_if_due();
    pico_playback_scheduler_task(&scheduler);

    fake_timestamp_us = epoch + 90000u;
    CHECK(pico_playback_queue_push(&queue, 100000u, key_release.bytes,
                                  key_release.len));
    pico_playback_scheduler_mark_sequence_ended(&scheduler);
    fire_fake_alarm_if_due();
    pico_playback_scheduler_task(&scheduler);

    fake_timestamp_us = epoch + 130000u;
    fire_fake_alarm_if_due();
    pico_playback_scheduler_task(&scheduler);

    CHECK(complete_calls == 1u && last_reason == PICO_UART_REASON_FINISHED);
    CHECK(last_metrics.dispatched_count == 4u);
    // One contiguous underrun interval, not one per empty poll.
    CHECK(last_metrics.underrun_count == 1u);
    check_mixed_timeline_dispatched();
}

/* ---- 3. wire layer: transport + protocol + mode_state, wired like main.c ---- */

enum { MAX_TX_FRAMES = 320 };

typedef struct {
    uint8_t type;
    uint16_t len;
    uint8_t payload[PICO_UART_PROTOCOL_MAX_PAYLOAD];
} tx_frame_t;

typedef struct {
    pico_uart_transport_t transport;
    pico_mode_state_t mode;
    pico_playback_queue_t queue;
    pico_playback_scheduler_t scheduler;
    uint32_t play_started_frames;
} harness_t;

static void harness_write_u32_le(uint8_t *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4u; ++i) {
        bytes[i] = (uint8_t)(value & 0xFFu);
        value >>= 8;
    }
}

static void harness_write_u64_le(uint8_t *bytes, uint64_t value) {
    for (unsigned i = 0; i < 8u; ++i) {
        bytes[i] = (uint8_t)(value & 0xFFu);
        value >>= 8;
    }
}

static uint64_t harness_read_u64_le(const uint8_t *bytes) {
    uint64_t value = 0u;
    for (unsigned i = 0; i < 8u; ++i) {
        value |= (uint64_t)bytes[i] << (8u * i);
    }
    return value;
}

static void harness_mode_changed(void *user, uint8_t state, uint8_t reason) {
    harness_t *harness = (harness_t *)user;
    const uint8_t payload[2] = {state, reason};
    (void)pico_uart_transport_queue_frame(
        &harness->transport, PICO_UART_MODE_CHANGED, payload, sizeof(payload));
}

static void harness_clear_queue(void *user) {
    harness_t *harness = (harness_t *)user;
    pico_playback_scheduler_stop(&harness->scheduler);
    pico_playback_queue_clear(&harness->queue);
    pico_playback_scheduler_reset_sequence(&harness->scheduler);
}

static void harness_noop(void *user) {
    (void)user;
}

static bool harness_send_buffer_status(harness_t *harness) {
    const uint16_t queued_count =
        (uint16_t)pico_playback_queue_count(&harness->queue);
    const uint16_t free_capacity =
        (uint16_t)pico_playback_queue_free_capacity(&harness->queue);
    const uint8_t payload[5] = {
        pico_mode_state_get(&harness->mode),
        (uint8_t)(queued_count & 0xFFu),
        (uint8_t)(queued_count >> 8),
        (uint8_t)(free_capacity & 0xFFu),
        (uint8_t)(free_capacity >> 8),
    };
    return pico_uart_transport_queue_frame(
        &harness->transport, PICO_UART_BUFFER_STATUS, payload, sizeof(payload));
}

// Mirrors main.c's playback_complete(): PLAY_FINISHED/PLAY_ABORTED, then
// PLAY_METRICS, then (FINISHED only) the PLAYING -> ARMED transition.
static void harness_complete(
    void *user,
    uint8_t reason,
    const pico_playback_scheduler_metrics_t *metrics) {
    harness_t *harness = (harness_t *)user;
    ++complete_calls;
    last_reason = reason;
    last_metrics = *metrics;
    (void)pico_uart_transport_queue_frame(
        &harness->transport,
        reason == PICO_UART_REASON_FINISHED ? PICO_UART_PLAY_FINISHED
                                           : PICO_UART_PLAY_ABORTED,
        NULL, 0u);
    uint8_t payload[33];
    harness_write_u32_le(payload, metrics->dispatched_count);
    harness_write_u32_le(payload + 4u, metrics->underrun_count);
    harness_write_u32_le(payload + 8u, (uint32_t)metrics->min_lateness_us);
    harness_write_u32_le(payload + 12u, (uint32_t)metrics->max_lateness_us);
    harness_write_u64_le(payload + 16u, (uint64_t)metrics->sum_lateness_us);
    harness_write_u32_le(payload + 24u, (uint32_t)metrics->p95_lateness_us);
    harness_write_u32_le(payload + 28u, (uint32_t)metrics->p99_lateness_us);
    payload[32] = (uint8_t)metrics->samples_truncated;
    (void)pico_uart_transport_queue_frame(
        &harness->transport, PICO_UART_PLAY_METRICS, payload, sizeof(payload));
    if (reason == PICO_UART_REASON_FINISHED) {
        (void)pico_mode_state_play_finish(&harness->mode);
    }
}

static void harness_init(harness_t *harness) {
    memset(harness, 0, sizeof(*harness));
    pico_uart_transport_init(&harness->transport);
    pico_playback_queue_init(&harness->queue);
    const pico_mode_state_callbacks_t mode_callbacks = {
        .all_release = harness_noop,
        .clear_physical = harness_noop,
        .clear_queue = harness_clear_queue,
        .mode_changed = harness_mode_changed,
        .user = harness,
    };
    pico_mode_state_init(&harness->mode, &mode_callbacks);
    const pico_playback_scheduler_callbacks_t scheduler_callbacks = {
        .send_report = fake_send_report,
        .on_complete = harness_complete,
        .on_underrun = count_underrun,
        .on_buffer_available = count_buffer_available,
        .user = harness,
    };
    pico_playback_scheduler_init(
        &harness->scheduler, &harness->queue, &scheduler_callbacks);
}

// Mirrors main.c's dispatch_command()/dispatch_queue_command() for the command
// types this scenario uses. Frame validation already happened in the
// transport, exactly as in firmware.
static void harness_dispatch(harness_t *harness, const pico_uart_frame_t *frame) {
    const uint8_t state = pico_mode_state_get(&harness->mode);
    switch (frame->type) {
        case PICO_UART_MODE_SET:
            (void)pico_mode_state_handle_mode_set(&harness->mode, frame->payload[0]);
            break;
        case PICO_UART_PLAY_START: {
            const uint64_t playback_start_us = time_us_64();
            if (pico_mode_state_play_start(&harness->mode)) {
                uint8_t payload[8];
                harness_write_u64_le(payload, playback_start_us);
                (void)pico_uart_transport_queue_frame(
                    &harness->transport, PICO_UART_PLAY_STARTED, payload,
                    sizeof(payload));
                ++harness->play_started_frames;
                pico_playback_scheduler_start(
                    &harness->scheduler, playback_start_us);
            }
            break;
        }
        case PICO_UART_QUEUE_CLEAR:
        case PICO_UART_QUEUE_EVENT:
        case PICO_UART_QUEUE_END:
            if (!pico_uart_queue_command_allowed(frame->type, state)) {
                pico_mode_state_protocol_error(&harness->mode);
                break;
            }
            if (frame->type == PICO_UART_QUEUE_CLEAR) {
                pico_playback_queue_clear(&harness->queue);
                pico_playback_scheduler_reset_sequence(&harness->scheduler);
                (void)harness_send_buffer_status(harness);
            } else if (frame->type == PICO_UART_QUEUE_EVENT) {
                const uint64_t offset_us = harness_read_u64_le(frame->payload);
                if (pico_playback_queue_push(
                        &harness->queue, offset_us, frame->payload + 9u,
                        (size_t)frame->payload[8])) {
                    (void)harness_send_buffer_status(harness);
                } else {
                    pico_mode_state_protocol_error(&harness->mode);
                }
            } else {
                pico_playback_scheduler_mark_sequence_ended(&harness->scheduler);
                if (state == PICO_UART_MODE_ARMED) {
                    (void)pico_uart_transport_queue_frame(
                        &harness->transport, PICO_UART_PLAY_READY, NULL, 0u);
                }
                (void)harness_send_buffer_status(harness);
            }
            break;
        default:
            pico_mode_state_protocol_error(&harness->mode);
            break;
    }
}

// One main-loop iteration in the firmware's order (main.c): parse, take the
// transport fault, dispatch every queued command, run the scheduler.
static void harness_step(harness_t *harness) {
    pico_uart_transport_poll(&harness->transport);
    if (pico_uart_transport_take_fault(&harness->transport)) {
        pico_mode_state_uart_fault(&harness->mode);
    }
    pico_uart_frame_t command;
    while (pico_uart_transport_pop_command(&harness->transport, &command)) {
        harness_dispatch(harness, &command);
    }
    pico_playback_scheduler_task(&harness->scheduler);
}

static void harness_feed(
    harness_t *harness,
    uint8_t type,
    const uint8_t *payload,
    uint16_t payload_len) {
    uint8_t encoded[PICO_UART_PARSER_CAPACITY];
    const size_t length = pico_uart_encode_frame(
        type, payload, payload_len, encoded, sizeof(encoded));
    CHECK(length != 0u);
    for (size_t i = 0u; i < length; ++i) {
        pico_uart_transport_rx_push_isr(&harness->transport, encoded[i]);
    }
    harness_step(harness);
}

// Drains the Pico-to-Zero TX ring and decodes it with the real codec.
static size_t harness_drain_tx(harness_t *harness, tx_frame_t *frames,
                               size_t max_frames) {
    uint8_t raw[PICO_UART_TX_RING_CAPACITY];
    size_t raw_len = 0u;
    uint8_t byte;
    while (raw_len < sizeof(raw) &&
           pico_uart_transport_pop_tx_byte(&harness->transport, &byte)) {
        raw[raw_len++] = byte;
    }
    size_t count = 0u;
    size_t offset = 0u;
    while (offset + 7u <= raw_len && count < max_frames) {
        if (raw[offset] != PICO_UART_PROTOCOL_MAGIC) {
            ++offset;
            continue;
        }
        const uint16_t payload_len = (uint16_t)raw[offset + 3u] |
                                     ((uint16_t)raw[offset + 4u] << 8);
        const size_t frame_len = 7u + payload_len;
        if (offset + frame_len > raw_len) {
            break;
        }
        pico_uart_frame_t frame;
        if (pico_uart_decode_frame(raw + offset, frame_len, &frame) !=
            PICO_UART_DECODE_OK) {
            ++offset;
            continue;
        }
        frames[count].type = frame.type;
        frames[count].len = frame.payload_len;
        memcpy(frames[count].payload, frame.payload, frame.payload_len);
        ++count;
        offset += frame_len;
    }
    return count;
}

static size_t count_frames_of_type(
    const tx_frame_t *frames, size_t count, uint8_t type) {
    size_t found = 0u;
    for (size_t i = 0u; i < count; ++i) {
        if (frames[i].type == type) {
            ++found;
        }
    }
    return found;
}

static const tx_frame_t *find_frame_of_type(
    const tx_frame_t *frames, size_t count, uint8_t type) {
    for (size_t i = 0u; i < count; ++i) {
        if (frames[i].type == type) {
            return &frames[i];
        }
    }
    return NULL;
}

static bool frame_occurs_before(
    const tx_frame_t *frames, size_t count, uint8_t first, uint8_t second) {
    for (size_t i = 0u; i < count; ++i) {
        if (frames[i].type == first) {
            return true;
        }
        if (frames[i].type == second) {
            return false;
        }
    }
    return false;
}

// The full real-device sequence, one QUEUE_EVENT per BUFFER_STATUS, exactly as
// Zero's PlaybackSession and tools/rtlink.py drive it -- but with the mouse
// reports actually carrying their 5- and 6-byte lengths.
static void test_wire_mixed_timeline_reaches_play_finished(void) {
    harness_t harness;
    tx_frame_t frames[MAX_TX_FRAMES];

    reset_all();
    send_ready = true;
    harness_init(&harness);
    fake_timestamp_us = 900000u;

    const uint8_t armed = PICO_UART_MODE_ARMED;
    harness_feed(&harness, PICO_UART_MODE_SET, &armed, 1u);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ARMED);
    size_t frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_MODE_CHANGED) == 1u);

    harness_feed(&harness, PICO_UART_QUEUE_CLEAR, NULL, 0u);
    frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(frame_count == 1u);
    CHECK(frames[0].type == PICO_UART_BUFFER_STATUS);
    CHECK(frames[0].len == 5u);
    CHECK(frames[0].payload[0] == PICO_UART_MODE_ARMED);
    CHECK(frames[0].payload[1] == 0u && frames[0].payload[2] == 0u);

    const report_t rel = make_rel(0x28u, 0xF6u);
    const report_t key_press = make_key(PICO_HID_USAGE_KEY_A);
    const report_t abs = make_abs(0x1000u, 0x2000u);
    const report_t key_release = make_key(0u);
    const report_t timeline[4] = {rel, key_press, abs, key_release};
    const uint64_t offsets[4] = {0u, 50000u, 80000u, 100000u};

    for (size_t index = 0u; index < 4u; ++index) {
        uint8_t payload[9u + PICO_HID_BOOT_KEYBOARD_REPORT_LEN];
        harness_write_u64_le(payload, offsets[index]);
        payload[8] = (uint8_t)timeline[index].len;
        memcpy(payload + 9u, timeline[index].bytes, timeline[index].len);
        harness_feed(&harness, PICO_UART_QUEUE_EVENT, payload,
                     (uint16_t)(9u + timeline[index].len));

        // No transport fault and no ERROR: a mixed length must be accepted.
        CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ARMED);
        CHECK(pico_playback_queue_count(&harness.queue) == index + 1u);

        frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
        CHECK(frame_count == 1u);
        CHECK(frames[0].type == PICO_UART_BUFFER_STATUS);
        CHECK(frames[0].payload[0] == PICO_UART_MODE_ARMED);
        CHECK(frames[0].payload[1] == (uint8_t)(index + 1u));
    }

    harness_feed(&harness, PICO_UART_QUEUE_END, NULL, 0u);
    frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(frame_count == 2u);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_PLAY_READY) == 1u);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_BUFFER_STATUS) == 1u);

    harness_feed(&harness, PICO_UART_PLAY_START, NULL, 0u);
    CHECK(harness.play_started_frames == 1u);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_PLAYING);

    // Busy-poll the rest of the run at 1 ms.
    for (uint32_t ms = 0u; ms <= 120u; ++ms) {
        fire_fake_alarm_if_due();
        harness_step(&harness);
        fake_timestamp_us += 1000u;
    }

    frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(complete_calls == 1u && last_reason == PICO_UART_REASON_FINISHED);
    CHECK(last_metrics.dispatched_count == 4u);
    CHECK(last_metrics.underrun_count == 0u);
    check_mixed_timeline_dispatched();

    const tx_frame_t *started =
        find_frame_of_type(frames, frame_count, PICO_UART_PLAY_STARTED);
    CHECK(started != NULL);
    if (started != NULL) {
        CHECK(started->len == 8u);
        CHECK(harness_read_u64_le(started->payload) == 900000u);
    }
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_PLAY_FINISHED) == 1u);
    const tx_frame_t *metrics =
        find_frame_of_type(frames, frame_count, PICO_UART_PLAY_METRICS);
    CHECK(metrics != NULL);
    if (metrics != NULL) {
        CHECK(metrics->len == 33u);
        CHECK(metrics->payload[0] == 4u);  // dispatched_count LE byte 0.
    }
    // PLAY_STARTED must reach the wire ahead of the run's own end frames.
    CHECK(frame_occurs_before(frames, frame_count, PICO_UART_PLAY_STARTED,
                              PICO_UART_PLAY_FINISHED));
    // And the run ends back in ARMED with the FINISHED reason.
    const uint8_t expected_armed[2] = {PICO_UART_MODE_ARMED,
                                       PICO_UART_REASON_FINISHED};
    bool found_armed = false;
    for (size_t i = 0u; i < frame_count; ++i) {
        if (frames[i].type == PICO_UART_MODE_CHANGED && frames[i].len == 2u &&
            frames[i].payload[0] == expected_armed[0] &&
            frames[i].payload[1] == expected_armed[1]) {
            found_armed = true;
        }
    }
    CHECK(found_armed);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ARMED);
}

// A QUEUE_EVENT whose declared report_len disagrees with its payload length is
// a transport fault, not a queue entry. The fault is taken on the next main
// loop iteration, which enters ERROR; PLAY_START then answers with
// MODE_CHANGED only and PLAY_STARTED never appears. This is the exact
// "frames are MODE_CHANGED only" shape seen on the device when the host writes
// a mouse report with the wrong framing.
static void test_mis_sized_queue_event_blocks_play_start(void) {
    harness_t harness;
    tx_frame_t frames[MAX_TX_FRAMES];

    reset_all();
    send_ready = true;
    harness_init(&harness);
    fake_timestamp_us = 1000000u;

    const uint8_t armed = PICO_UART_MODE_ARMED;
    harness_feed(&harness, PICO_UART_MODE_SET, &armed, 1u);
    (void)harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    harness_feed(&harness, PICO_UART_QUEUE_CLEAR, NULL, 0u);
    (void)harness_drain_tx(&harness, frames, MAX_TX_FRAMES);

    // 5-byte relative report, but declared with the 17-byte keyboard payload
    // length (a host that pads the report but keeps report_len = 5).
    uint8_t payload[9u + PICO_HID_BOOT_KEYBOARD_REPORT_LEN];
    memset(payload, 0, sizeof(payload));
    harness_write_u64_le(payload, 0u);
    payload[8] = (uint8_t)PICO_HID_MOUSE_REL_REPORT_LEN;
    const report_t bad_rel = make_rel(0x10u, 0x20u);
    memcpy(payload + 9u, bad_rel.bytes, bad_rel.len);
    harness_feed(&harness, PICO_UART_QUEUE_EVENT, payload, sizeof(payload));

    CHECK(pico_playback_queue_count(&harness.queue) == 0u);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ERROR);
    const pico_uart_transport_stats_t stats =
        pico_uart_transport_get_stats(&harness.transport);
    CHECK(stats.invalid_frames == 1u);
    (void)harness_drain_tx(&harness, frames, MAX_TX_FRAMES);

    // PLAY_START in ERROR: refused, so the whole run is silent except
    // MODE_CHANGED.
    harness_feed(&harness, PICO_UART_PLAY_START, NULL, 0u);
    const size_t frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(frame_count == 1u);
    CHECK(frames[0].type == PICO_UART_MODE_CHANGED);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_PLAY_STARTED) == 0u);
    CHECK(harness.play_started_frames == 0u);
    CHECK(!pico_playback_scheduler_is_running(&harness.scheduler));
    CHECK(complete_calls == 0u);
}

// The inverse host mistake: an absolute-mouse (6-byte) report padded out to
// the keyboard length with report_len = 8. The Pico accepts it -- as a
// keyboard report. Nothing hangs, but the pointer event is silently delivered
// to the keyboard interface, which is why a padded timeline misbehaves instead
// of failing cleanly.
static void test_padded_absolute_report_is_accepted_as_keyboard(void) {
    harness_t harness;
    tx_frame_t frames[MAX_TX_FRAMES];

    reset_all();
    send_ready = true;
    harness_init(&harness);
    fake_timestamp_us = 1000000u;

    const uint8_t armed = PICO_UART_MODE_ARMED;
    harness_feed(&harness, PICO_UART_MODE_SET, &armed, 1u);
    (void)harness_drain_tx(&harness, frames, MAX_TX_FRAMES);

    const report_t abs = make_abs(0x1000u, 0x2000u);
    uint8_t payload[9u + PICO_HID_BOOT_KEYBOARD_REPORT_LEN];
    memset(payload, 0, sizeof(payload));
    harness_write_u64_le(payload, 0u);
    payload[8] = (uint8_t)PICO_HID_BOOT_KEYBOARD_REPORT_LEN;
    memcpy(payload + 9u, abs.bytes, abs.len);
    harness_feed(&harness, PICO_UART_QUEUE_EVENT, payload, sizeof(payload));

    CHECK(pico_playback_queue_count(&harness.queue) == 1u);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ARMED);
    pico_playback_queue_event_t event;
    CHECK(pico_playback_queue_peek(&harness.queue, &event));
    CHECK(event.report_len == PICO_HID_BOOT_KEYBOARD_REPORT_LEN);
    CHECK(pico_hid_report_kind_from_len(event.report_len) ==
          PICO_HID_REPORT_KIND_KEYBOARD);
}

// A full TX ring makes main.c's unguarded PLAY_STARTED enqueue fail: main.c
// discards pico_uart_transport_queue_frame()'s return value, so the frame is
// dropped silently while the MODE_CHANGED queued just before it (9 bytes vs
// PLAY_STARTED's 15) still fits. The run then starts with Zero never seeing
// PLAY_STARTED -- the exact "only MODE_CHANGED arrived" signature -- and only
// PICO_STATUS.tx_dropped records that anything went wrong. On device this
// needs a saturated 2048-byte TX ring (Zero not draining), i.e. timing, which
// is why it cannot show up in a functional host test of the mixed lengths.
static void test_full_tx_ring_drops_play_started_silently(void) {
    harness_t harness;
    tx_frame_t frames[MAX_TX_FRAMES];

    reset_all();
    send_ready = true;
    harness_init(&harness);
    fake_timestamp_us = 1000000u;

    const uint8_t armed = PICO_UART_MODE_ARMED;
    harness_feed(&harness, PICO_UART_MODE_SET, &armed, 1u);
    (void)harness_drain_tx(&harness, frames, MAX_TX_FRAMES);

    // 291 zero-payload PONG frames are 7 bytes each: 2037 of the 2048 TX
    // bytes, leaving exactly 11 free -- room for MODE_CHANGED (9) but not
    // for PLAY_STARTED (15).
    for (uint32_t i = 0u; i < 291u; ++i) {
        CHECK(pico_uart_transport_queue_frame(
            &harness.transport, PICO_UART_PONG, NULL, 0u));
    }

    harness_feed(&harness, PICO_UART_PLAY_START, NULL, 0u);
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_PLAYING);
    CHECK(pico_playback_scheduler_is_running(&harness.scheduler));
    const pico_uart_transport_stats_t stats =
        pico_uart_transport_get_stats(&harness.transport);
    CHECK(stats.tx_dropped == 1u);

    const size_t frame_count = harness_drain_tx(&harness, frames, MAX_TX_FRAMES);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_PONG) == 291u);
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_MODE_CHANGED) == 1u);
    // PLAY_STARTED was dropped by the transport, yet main.c ignores that.
    CHECK(count_frames_of_type(frames, frame_count, PICO_UART_PLAY_STARTED) == 0u);
}

int main(void) {
    test_mixed_lengths_survive_the_ring_wrap();
    test_mixed_lengths_are_not_normalized_across_kinds();
    test_prebuffered_mixed_timeline_finishes();
    test_mixed_timeline_retries_busy_mouse_head();
    test_streamed_mixed_timeline_finishes();
    test_wire_mixed_timeline_reaches_play_finished();
    test_mis_sized_queue_event_blocks_play_start();
    test_padded_absolute_report_is_accepted_as_keyboard();
    test_full_tx_ring_drops_play_started_silently();
    return failures == 0 ? 0 : 1;
}
