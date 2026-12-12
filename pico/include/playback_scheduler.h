#ifndef PICO_KEYBOARD_RT_PLAYBACK_SCHEDULER_H
#define PICO_KEYBOARD_RT_PLAYBACK_SCHEDULER_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "hid_boot_keyboard.h"
#include "pico/time.h"
#include "playback_queue.h"

enum {
    // Fixed-capacity raw lateness sample log for one playback run. 2048
    // int32_t entries is 8KB, comfortably covering the 1000-event acceptance
    // target (Issue #7) with headroom. Dispatches beyond this many still
    // update min/max/sum/count exactly in O(1); only the retained sample
    // prefix backs the end-of-run percentile calculation, and
    // samples_truncated records when that happened.
    PICO_PLAYBACK_SCHEDULER_MAX_SAMPLES = 2048u,

    // How long a persistent underrun (queue empty, sequence not yet ended)
    // may continue before the main loop treats it as a stall rather than
    // ordinary streaming-refill jitter and forces ERROR (Issue #10). Chosen
    // to match the Pi Zero side's existing 2.0-second PlaybackSession
    // mode_timeout default (zero/app/playback.py) and to comfortably exceed
    // normal streaming-refill jitter over UART while still bounding an
    // actually-stalled run within a reasonable safety margin.
    PICO_PLAYBACK_SCHEDULER_WATCHDOG_TIMEOUT_US = 2000000u,

    // How long the same queue head event may keep being retried after
    // send_report() reports "HID endpoint busy" before the run is declared
    // stalled and aborted. The retry loop deliberately leaves the event
    // queued, so an endpoint that never becomes ready again (a wedged
    // device-side endpoint, a host that stopped polling) would otherwise
    // spin forever: the queue is never empty, so the underrun watchdog above
    // can never fire, and PLAY_FINISHED/PLAY_ABORTED/PLAY_METRICS never get
    // emitted. 250ms is far longer than one USB frame (1ms) -- a healthy
    // endpoint simply cannot stay busy that long -- and far shorter than the
    // 2-second underrun watchdog, so this always resolves first and reports a
    // distinct, actionable end of run.
    PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US = 250000u,
};

// Fixed-size RT metrics for one playback run, reported once in the
// PLAY_METRICS frame when the run ends (naturally or via abort). See
// docs/protocol.md for the wire payload this maps onto.
typedef struct {
    uint32_t dispatched_count;
    uint32_t underrun_count;
    int32_t min_lateness_us;
    int32_t max_lateness_us;
    int64_t sum_lateness_us;
    // Nearest-rank percentiles (rank = ceil(p * n / 100), 1-based, into the
    // ascending-sorted retained lateness samples) computed once at run end;
    // zero when dispatched_count is zero.
    int32_t p95_lateness_us;
    int32_t p99_lateness_us;
    bool samples_truncated;
} pico_playback_scheduler_metrics_t;

// 再生イベントはキーボード（8 バイト）とマウス（4 バイト）の両方を運ぶので、
// レポート長も一緒に渡す。
typedef bool (*pico_playback_scheduler_send_t)(
    void *user,
    const uint8_t *report,
    size_t report_len);

// Invoked exactly once per run, either when the queue drains naturally
// (reason == PICO_UART_REASON_FINISHED) or when the run is interrupted by
// pico_playback_scheduler_stop() before that (reason ==
// PICO_UART_REASON_ABORTED). metrics reflects only events dispatched before
// the run ended.
typedef void (*pico_playback_scheduler_complete_t)(
    void *user,
    uint8_t reason,
    const pico_playback_scheduler_metrics_t *metrics);

// Emitted once when a non-ended sequence first runs out of queued events.
// elapsed_offset_us is measured from the unchanged Pico playback epoch.
typedef void (*pico_playback_scheduler_underrun_t)(
    void *user,
    uint64_t elapsed_offset_us,
    uint16_t free_capacity);

// Emitted when a streaming queue transitions from full to having space, so
// Zero can obtain fresh flow-control credit without polling or scheduling.
typedef void (*pico_playback_scheduler_buffer_available_t)(void *user);

typedef struct {
    pico_playback_scheduler_send_t send_report;
    pico_playback_scheduler_complete_t on_complete;
    pico_playback_scheduler_underrun_t on_underrun;
    pico_playback_scheduler_buffer_available_t on_buffer_available;
    void *user;
} pico_playback_scheduler_callbacks_t;

typedef struct {
    pico_playback_queue_t *queue;
    pico_playback_scheduler_callbacks_t callbacks;

    bool running;
    bool sequence_ended;
    bool waiting_for_event;
    bool underrun_active;
    uint64_t playback_start_us;
    uint64_t next_deadline_us;
    // time_us_64() at the leading edge of the current underrun interval
    // (when underrun_active transitioned to true). Only meaningful while
    // underrun_active is true; used by pico_playback_scheduler_watchdog_expired
    // to detect a persistent (not merely transient) underrun.
    uint64_t underrun_since_us;

    // ISR<->main-loop handoff. The alarm callback runs in interrupt context
    // and must not call TinyUSB; it only records that a deadline elapsed.
    // The main loop's task() is the only place HID reports are sent from.
    atomic_bool alarm_fired;
    alarm_id_t alarm_id;
    bool alarm_armed;

    // HID-retry stall accounting. retry_active is true while the current
    // queue head event has been rejected by send_report() at least once
    // without being popped; retry_start_us is when that streak began. Once
    // the streak reaches PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US the run
    // is finished with reason ABORTED and stall_requested is latched for the
    // main loop to convert into an ERROR transition.
    bool retry_active;
    uint64_t retry_start_us;
    bool stall_requested;

    // O(1) running metrics, updated on every successful dispatch.
    uint32_t dispatched_count;
    uint32_t underrun_count;
    int32_t min_lateness_us;
    int32_t max_lateness_us;
    int64_t sum_lateness_us;

    // Raw sample log, sorted in place and reduced to percentiles once the
    // run ends. See PICO_PLAYBACK_SCHEDULER_MAX_SAMPLES above.
    int32_t lateness_samples[PICO_PLAYBACK_SCHEDULER_MAX_SAMPLES];
    uint32_t sample_count;
    bool samples_truncated;
} pico_playback_scheduler_t;

void pico_playback_scheduler_init(
    pico_playback_scheduler_t *scheduler,
    pico_playback_queue_t *queue,
    const pico_playback_scheduler_callbacks_t *callbacks);

// Starts draining `queue` against `playback_start_us` as the absolute
// playback epoch (every event's deadline is playback_start_us + its
// offset_us). Resets this run's metrics. No-op if already running.
void pico_playback_scheduler_start(
    pico_playback_scheduler_t *scheduler,
    uint64_t playback_start_us);

// Begins a newly loaded sequence. Call with the scheduler stopped when
// QUEUE_CLEAR (or a mode transition that discards the queue) is processed.
void pico_playback_scheduler_reset_sequence(
    pico_playback_scheduler_t *scheduler);

// Marks that no more QUEUE_EVENTs will arrive for the current sequence.
// May be called before PLAY_START or while the scheduler is running.
void pico_playback_scheduler_mark_sequence_ended(
    pico_playback_scheduler_t *scheduler);

// Cancels any armed hardware alarm and ends the run early, invoking
// on_complete with reason PICO_UART_REASON_ABORTED and the metrics collected
// so far. Does not touch the queue itself -- the caller is responsible for
// discarding it afterward. No-op if not running.
void pico_playback_scheduler_stop(pico_playback_scheduler_t *scheduler);

// Must be called unconditionally on every main-loop iteration, regardless of
// running state. Drains every event whose deadline is already due (via the
// alarm-fired flag or a direct time_us_64() comparison), retrying the same
// head event without popping it when send_report fails so order and content
// are preserved. That retry is bounded: once the same head event has been
// rejected for PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US, the run ends
// with reason PICO_UART_REASON_ABORTED (so on_complete still reports
// PLAY_ABORTED + PLAY_METRICS) and a stall request is latched for the main
// loop to convert into ERROR; see pico_playback_scheduler_take_stall_request.
// Arms a single hardware alarm for the next deadline once one remains in the
// future. An empty ended sequence completes normally; an empty open sequence
// remains running and reports one underrun per empty interval while it waits
// for streaming refill.
void pico_playback_scheduler_task(pico_playback_scheduler_t *scheduler);

bool pico_playback_scheduler_is_running(
    const pico_playback_scheduler_t *scheduler);

// True iff the scheduler has been continuously underrun (queue empty,
// sequence not yet ended) for at least
// PICO_PLAYBACK_SCHEDULER_WATCHDOG_TIMEOUT_US, i.e. a persistent underrun
// rather than the transient kind begin_underrun()/arm_next() already recover
// from automatically. Pure query: does not itself change scheduler state.
// NULL-safe.
bool pico_playback_scheduler_watchdog_expired(
    const pico_playback_scheduler_t *scheduler, uint64_t now_us);

// Consumes a pending "this run stalled on an undeliverable HID report" flag.
// Returns true exactly once per stalled run, then false until the next stall.
// The run is already over when this is true (on_complete ran with reason
// ABORTED, so PLAY_ABORTED and PLAY_METRICS are already queued): the main
// loop converts the request into an ERROR transition, which releases all keys,
// discards the queue and blocks input until a CRC-checked MODE_SET(PASS).
// This cannot be done from inside task()'s own on_complete callback because
// that would re-enter the mode state machine and clear the queue underneath
// the scheduler that is still unwinding. NULL-safe.
bool pico_playback_scheduler_take_stall_request(
    pico_playback_scheduler_t *scheduler);

#endif  // PICO_KEYBOARD_RT_PLAYBACK_SCHEDULER_H
