// End-to-end proof of the HID-stall escape hatch added alongside the bounded
// playback retry, wired exactly like src/main.c:
//
//   scheduler task() -> PLAY_ABORTED + PLAY_METRICS (reason ABORTED)
//                    -> pico_playback_scheduler_take_stall_request()
//                    -> pico_mode_state_underrun_fault() -> ERROR
//
// The on-hardware symptom this covers is "PLAY_STARTED arrives, playback never
// ends": the HID endpoint stops accepting reports, the scheduler keeps retrying
// the same head event (so the queue is never empty and the underrun watchdog
// can never fire), and no end-of-run frame is ever emitted, leaving the UI in
// PLAYING forever. This test drives the real scheduler, mode state and frame
// codec, and asserts the run terminates with the two abort frames, that exactly
// one stall request is raised, and that the Pico reaches ERROR (all-keys
// release issued, queue discarded, physical input blocked).
//
// main.c itself links TinyUSB and cannot run on the host, so the main-loop
// iteration below is a faithful re-implementation of it, not production code.

#include "playback_scheduler.h"

#include <stdio.h>
#include <string.h>

#include "hid_report.h"
#include "mode_state.h"
#include "playback_queue.h"
#include "uart_protocol.h"
#include "uart_transport.h"

static int failures;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,   \
                    #condition);                                                \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

/* ---- pico/time.h alarm API fake (same shape as the other scheduler tests) */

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

/* ---- harness: transport + mode state + queue + scheduler, as in main.c ---- */

typedef struct {
    pico_uart_transport_t transport;
    pico_mode_state_t mode;
    pico_playback_queue_t queue;
    pico_playback_scheduler_t scheduler;
    uint32_t all_release_calls;
    uint32_t clear_physical_calls;
} harness_t;

static harness_t harness;

// The device-side endpoint that never becomes ready again.
static uint32_t send_calls;

static bool stalled_send_report(
    void *user,
    const uint8_t *report,
    size_t report_len) {
    (void)user;
    (void)report;
    (void)report_len;
    ++send_calls;
    return false;
}

static void harness_mode_changed(void *user, uint8_t state, uint8_t reason) {
    harness_t *h = (harness_t *)user;
    const uint8_t payload[2] = {state, reason};
    (void)pico_uart_transport_queue_frame(
        &h->transport, PICO_UART_MODE_CHANGED, payload, sizeof(payload));
}

static void harness_complete(
    void *user,
    uint8_t reason,
    const pico_playback_scheduler_metrics_t *metrics) {
    harness_t *h = (harness_t *)user;
    if (reason == PICO_UART_REASON_FINISHED) {
        (void)pico_uart_transport_queue_frame(
            &h->transport, PICO_UART_PLAY_FINISHED, NULL, 0u);
    } else {
        (void)pico_uart_transport_queue_frame(
            &h->transport, PICO_UART_PLAY_ABORTED, NULL, 0u);
    }
    // Payload shape is irrelevant here (docs/protocol.md owns it); the type
    // and its ordering ahead of MODE_CHANGED are what this test pins.
    uint8_t payload[33] = {0u};
    payload[0] = (uint8_t)(metrics->dispatched_count & 0xFFu);
    (void)pico_uart_transport_queue_frame(
        &h->transport, PICO_UART_PLAY_METRICS, payload, sizeof(payload));
}

static void harness_all_release(void *user) {
    harness_t *h = (harness_t *)user;
    ++h->all_release_calls;
}

static void harness_clear_physical(void *user) {
    harness_t *h = (harness_t *)user;
    ++h->clear_physical_calls;
}

// main.c's mode_clear_queue(): stop before discarding, then reset the sequence.
static void harness_clear_queue(void *user) {
    harness_t *h = (harness_t *)user;
    pico_playback_scheduler_stop(&h->scheduler);
    pico_playback_queue_clear(&h->queue);
    pico_playback_scheduler_reset_sequence(&h->scheduler);
}

static void harness_init(void) {
    memset(&harness, 0, sizeof(harness));
    fake_timestamp_us = 0u;
    next_alarm_id = 0;
    fake_alarm_pending = false;
    fake_alarm_callback = NULL;
    fake_alarm_user_data = NULL;
    send_calls = 0u;

    pico_uart_transport_init(&harness.transport);
    pico_playback_queue_init(&harness.queue);

    const pico_mode_state_callbacks_t mode_callbacks = {
        .all_release = harness_all_release,
        .clear_physical = harness_clear_physical,
        .clear_queue = harness_clear_queue,
        .mode_changed = harness_mode_changed,
        .user = &harness,
    };
    pico_mode_state_init(&harness.mode, &mode_callbacks);

    const pico_playback_scheduler_callbacks_t scheduler_callbacks = {
        .send_report = stalled_send_report,
        .on_complete = harness_complete,
        .on_underrun = NULL,
        .on_buffer_available = NULL,
        .user = &harness,
    };
    pico_playback_scheduler_init(
        &harness.scheduler, &harness.queue, &scheduler_callbacks);
}

static void write_u64_le(uint8_t *bytes, uint64_t value) {
    for (unsigned i = 0u; i < 8u; ++i) {
        bytes[i] = (uint8_t)(value & 0xFFu);
        value >>= 8;
    }
}

// main.c's dispatch_command()/dispatch_queue_command(), limited to the commands
// this scenario sends. Frame validation already happened in the transport.
static void harness_dispatch(const pico_uart_frame_t *frame) {
    const uint8_t state = pico_mode_state_get(&harness.mode);
    switch (frame->type) {
        case PICO_UART_MODE_SET:
            (void)pico_mode_state_handle_mode_set(&harness.mode, frame->payload[0]);
            break;
        case PICO_UART_PLAY_START: {
            const uint64_t playback_start_us = time_us_64();
            if (pico_mode_state_play_start(&harness.mode)) {
                uint8_t payload[8];
                write_u64_le(payload, playback_start_us);
                (void)pico_uart_transport_queue_frame(
                    &harness.transport, PICO_UART_PLAY_STARTED, payload,
                    sizeof(payload));
                pico_playback_scheduler_start(
                    &harness.scheduler, playback_start_us);
            }
            break;
        }
        case PICO_UART_QUEUE_CLEAR:
        case PICO_UART_QUEUE_EVENT:
        case PICO_UART_QUEUE_END:
            if (!pico_uart_queue_command_allowed(frame->type, state)) {
                pico_mode_state_protocol_error(&harness.mode);
                break;
            }
            if (frame->type == PICO_UART_QUEUE_CLEAR) {
                pico_playback_queue_clear(&harness.queue);
                pico_playback_scheduler_reset_sequence(&harness.scheduler);
            } else if (frame->type == PICO_UART_QUEUE_EVENT) {
                uint64_t offset_us = 0u;
                for (unsigned i = 0u; i < 8u; ++i) {
                    offset_us |= (uint64_t)frame->payload[i] << (8u * i);
                }
                CHECK(pico_playback_queue_push(
                    &harness.queue, offset_us, frame->payload + 9u,
                    (size_t)frame->payload[8]));
            } else {
                pico_playback_scheduler_mark_sequence_ended(&harness.scheduler);
            }
            break;
        default:
            pico_mode_state_protocol_error(&harness.mode);
            break;
    }
}

// One main-loop iteration in main.c's order, including the new stall check.
static void harness_step(void) {
    pico_uart_transport_poll(&harness.transport);
    if (pico_uart_transport_take_fault(&harness.transport)) {
        pico_mode_state_uart_fault(&harness.mode);
    }
    pico_uart_frame_t command;
    while (pico_uart_transport_pop_command(&harness.transport, &command)) {
        harness_dispatch(&command);
    }
    pico_playback_scheduler_task(&harness.scheduler);
    if (pico_playback_scheduler_take_stall_request(&harness.scheduler)) {
        pico_mode_state_underrun_fault(&harness.mode);
    }
}

static void harness_feed(
    uint8_t type,
    const uint8_t *payload,
    uint16_t payload_len) {
    uint8_t encoded[PICO_UART_PARSER_CAPACITY];
    const size_t length = pico_uart_encode_frame(
        type, payload, payload_len, encoded, sizeof(encoded));
    CHECK(length != 0u);
    for (size_t i = 0u; i < length; ++i) {
        pico_uart_transport_rx_push_isr(&harness.transport, encoded[i]);
    }
    harness_step();
}

/* ---- TX drain ---- */

enum { MAX_TX_FRAMES = 32 };

typedef struct {
    uint8_t type;
    uint8_t payload[PICO_UART_PROTOCOL_MAX_PAYLOAD];
    uint16_t len;
} tx_frame_t;

static size_t drain_tx(tx_frame_t *frames, size_t max_frames) {
    uint8_t raw[PICO_UART_TX_RING_CAPACITY];
    size_t raw_len = 0u;
    uint8_t byte;
    while (raw_len < sizeof(raw) &&
           pico_uart_transport_pop_tx_byte(&harness.transport, &byte)) {
        raw[raw_len++] = byte;
    }
    size_t count = 0u;
    size_t offset = 0u;
    while (offset + PICO_UART_PROTOCOL_HEADER_LEN <= raw_len &&
           count < max_frames) {
        if (raw[offset] != PICO_UART_PROTOCOL_MAGIC) {
            ++offset;
            continue;
        }
        const uint16_t payload_len = (uint16_t)raw[offset + 3u] |
                                     ((uint16_t)raw[offset + 4u] << 8);
        const size_t frame_len = PICO_UART_PROTOCOL_HEADER_LEN + payload_len +
                                 PICO_UART_PROTOCOL_CRC_LEN;
        if (offset + frame_len > raw_len) {
            break;
        }
        pico_uart_frame_t frame;
        if (pico_uart_decode_frame(raw + offset, frame_len, &frame) ==
            PICO_UART_DECODE_OK) {
            frames[count].type = frame.type;
            frames[count].len = frame.payload_len;
            memcpy(frames[count].payload, frame.payload, frame.payload_len);
            ++count;
        }
        offset += frame_len;
    }
    return count;
}

/* ---- the scenario ---- */

static void test_stalled_hid_playback_reports_aborted_then_enters_error(void) {
    harness_init();

    // ARMED, one queued press, sequence closed, PLAY_START.
    const uint8_t armed = PICO_UART_MODE_ARMED;
    harness_feed(PICO_UART_MODE_SET, &armed, 1u);
    harness_feed(PICO_UART_QUEUE_CLEAR, NULL, 0u);
    uint8_t event_payload[9u + PICO_HID_BOOT_KEYBOARD_REPORT_LEN] = {0u};
    write_u64_le(event_payload, 0u);
    event_payload[8] = PICO_HID_BOOT_KEYBOARD_REPORT_LEN;
    event_payload[9u + 2u] = PICO_HID_USAGE_KEY_A;
    harness_feed(PICO_UART_QUEUE_EVENT, event_payload, sizeof(event_payload));
    harness_feed(PICO_UART_QUEUE_END, NULL, 0u);

    harness_feed(PICO_UART_PLAY_START, NULL, 0u);

    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_PLAYING);
    CHECK(pico_playback_scheduler_is_running(&harness.scheduler));
    // Every transition so far has already issued its mandatory all-keys
    // release; the ERROR entry below must add exactly one more.
    const uint32_t releases_before_error = harness.all_release_calls;
    CHECK(releases_before_error >= 1u);
    tx_frame_t pre[6];
    size_t pre_count = drain_tx(pre, 6u);
    bool saw_started = false;
    for (size_t i = 0u; i < pre_count; ++i) {
        if (pre[i].type == PICO_UART_PLAY_STARTED) {
            saw_started = true;
        }
    }
    CHECK(saw_started);

    // The endpoint rejects the head event forever. Poll like the busy PLAYING
    // loop (1ms per iteration) and stop as soon as the stall request appears.
    const uint32_t poll_budget_ms = 2000u;
    uint32_t elapsed_ms = 0u;
    bool stall_seen = false;
    while (elapsed_ms <= poll_budget_ms && !stall_seen) {
        fake_timestamp_us += 1000u;
        fire_fake_alarm_if_due();
        pico_playback_scheduler_task(&harness.scheduler);
        stall_seen = pico_playback_scheduler_take_stall_request(
            &harness.scheduler);
        if (stall_seen) {
            // main.c converts it immediately, in the same iteration.
            pico_mode_state_underrun_fault(&harness.mode);
        } else {
            CHECK(pico_playback_scheduler_is_running(&harness.scheduler));
        }
        ++elapsed_ms;
    }

    // Bounded: the run gave up roughly at the 250ms retry cap -- never at the
    // 2-second underrun watchdog, which structurally cannot fire here (the
    // queue still holds the undelivered event) -- and the endpoint never
    // accepted a report.
    CHECK(stall_seen);
    CHECK(elapsed_ms >= 250u && elapsed_ms <= 260u);
    CHECK((uint64_t)elapsed_ms * 1000u >=
          PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US);
    CHECK(elapsed_ms * 1000u < PICO_PLAYBACK_SCHEDULER_WATCHDOG_TIMEOUT_US);
    CHECK(send_calls > 1u);
    CHECK(!pico_playback_scheduler_is_running(&harness.scheduler));

    // ERROR: all-keys release issued once more, queue discarded, input blocked.
    CHECK(pico_mode_state_get(&harness.mode) == PICO_UART_MODE_ERROR);
    CHECK(harness.all_release_calls == releases_before_error + 1u);
    CHECK(harness.clear_physical_calls >= 2u);
    CHECK(pico_playback_queue_count(&harness.queue) == 0u);
    CHECK(!pico_mode_state_accepts_physical(&harness.mode));

    // Wire order: PLAY_ABORTED, then PLAY_METRICS, then MODE_CHANGED(ERROR,
    // UNDERRUN) -- the same order every other playback-abort path produces, so
    // Zero needs no new handling.
    tx_frame_t frames[MAX_TX_FRAMES];
    const size_t count = drain_tx(frames, MAX_TX_FRAMES);
    CHECK(count == 3u);
    if (count == 3u) {
        CHECK(frames[0].type == PICO_UART_PLAY_ABORTED);
        CHECK(frames[1].type == PICO_UART_PLAY_METRICS);
        CHECK(frames[1].len == 33u);
        CHECK(frames[2].type == PICO_UART_MODE_CHANGED);
        CHECK(frames[2].payload[0] == PICO_UART_MODE_ERROR);
        CHECK(frames[2].payload[1] == PICO_UART_REASON_UNDERRUN);
        // No report was ever dispatched, so the run's metrics say so.
        CHECK(frames[1].payload[0] == 0u);
    }

    // No second abort and no repeated stall request: the ERROR transition's
    // own clear_queue -> stop() must not re-report this run.
    fake_timestamp_us += 1000000u;
    harness_step();
    CHECK(drain_tx(frames, MAX_TX_FRAMES) == 0u);
    CHECK(harness.all_release_calls == releases_before_error + 1u);
}

int main(void) {
    test_stalled_hid_playback_reports_aborted_then_enters_error();
    return failures == 0 ? 0 : 1;
}
