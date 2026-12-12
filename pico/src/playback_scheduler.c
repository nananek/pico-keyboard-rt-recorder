#include "playback_scheduler.h"

#include <string.h>

#include "uart_protocol.h"

// Interrupt context only: records that an armed deadline elapsed and returns
// immediately. Per AGENT.md, alarm callbacks must hand USB work off to the
// main loop rather than calling TinyUSB directly, so this does nothing else.
static int64_t alarm_isr(alarm_id_t id, void *user_data) {
    (void)id;
    pico_playback_scheduler_t *scheduler = (pico_playback_scheduler_t *)user_data;
    atomic_store_explicit(&scheduler->alarm_fired, true, memory_order_relaxed);
    // A nonzero return would ask the SDK to auto-reschedule this same alarm;
    // task() computes and arms each next deadline explicitly instead.
    return 0;
}

static void record_lateness(
    pico_playback_scheduler_t *scheduler,
    int32_t lateness_us) {
    if (scheduler->dispatched_count == 0u) {
        scheduler->min_lateness_us = lateness_us;
        scheduler->max_lateness_us = lateness_us;
    } else {
        if (lateness_us < scheduler->min_lateness_us) {
            scheduler->min_lateness_us = lateness_us;
        }
        if (lateness_us > scheduler->max_lateness_us) {
            scheduler->max_lateness_us = lateness_us;
        }
    }
    scheduler->sum_lateness_us += lateness_us;
    ++scheduler->dispatched_count;
    if (scheduler->sample_count < PICO_PLAYBACK_SCHEDULER_MAX_SAMPLES) {
        scheduler->lateness_samples[scheduler->sample_count] = lateness_us;
        ++scheduler->sample_count;
    } else {
        scheduler->samples_truncated = true;
    }
}

// Ascending insertion sort over at most PICO_PLAYBACK_SCHEDULER_MAX_SAMPLES
// entries. Runs once at the end of a playback run (never from task()'s hot
// path), so its worst-case O(n^2) cost is not a real-time concern.
static void sort_samples(int32_t *samples, uint32_t count) {
    for (uint32_t i = 1u; i < count; ++i) {
        const int32_t key = samples[i];
        uint32_t j = i;
        while (j > 0u && samples[j - 1u] > key) {
            samples[j] = samples[j - 1u];
            --j;
        }
        samples[j] = key;
    }
}

// Nearest-rank percentile: rank = ceil(p * count / 100), 1-based, into an
// ascending-sorted array. `sorted` must already be sorted; count == 0
// returns 0.
static int32_t percentile(const int32_t *sorted, uint32_t count, uint32_t p) {
    if (count == 0u) {
        return 0;
    }
    uint32_t rank = (p * count + 99u) / 100u;
    if (rank < 1u) {
        rank = 1u;
    }
    if (rank > count) {
        rank = count;
    }
    return sorted[rank - 1u];
}

static void finish(pico_playback_scheduler_t *scheduler, uint8_t reason) {
    scheduler->running = false;
    scheduler->retry_active = false;
    sort_samples(scheduler->lateness_samples, scheduler->sample_count);
    const pico_playback_scheduler_metrics_t metrics = {
        .dispatched_count = scheduler->dispatched_count,
        .underrun_count = scheduler->underrun_count,
        .min_lateness_us = scheduler->min_lateness_us,
        .max_lateness_us = scheduler->max_lateness_us,
        .sum_lateness_us = scheduler->sum_lateness_us,
        .p95_lateness_us =
            percentile(scheduler->lateness_samples, scheduler->sample_count, 95u),
        .p99_lateness_us =
            percentile(scheduler->lateness_samples, scheduler->sample_count, 99u),
        .samples_truncated = scheduler->samples_truncated,
    };
    if (scheduler->callbacks.on_complete != NULL) {
        scheduler->callbacks.on_complete(scheduler->callbacks.user, reason, &metrics);
    }
}

// Ends a run whose head event the HID endpoint refused for longer than
// PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US. This takes the ordinary abort
// path -- on_complete fires with reason ABORTED, so PLAY_ABORTED and
// PLAY_METRICS reach Zero exactly as for PLAY_ABORT -- and separately latches
// the stall request that the main loop turns into ERROR. Keeping the ERROR
// transition out of here matters: on_complete runs inside task(), whose caller
// may not re-enter the mode state machine (that discards the queue the
// scheduler is still using).
static void abort_stalled_run(pico_playback_scheduler_t *scheduler) {
    if (scheduler->alarm_armed) {
        (void)cancel_alarm(scheduler->alarm_id);
        scheduler->alarm_armed = false;
    }
    atomic_store_explicit(&scheduler->alarm_fired, false, memory_order_relaxed);
    scheduler->retry_active = false;
    scheduler->stall_requested = true;
    finish(scheduler, PICO_UART_REASON_ABORTED);
}

static void begin_underrun(pico_playback_scheduler_t *scheduler) {
    scheduler->waiting_for_event = true;
    if (scheduler->underrun_active) {
        return;
    }
    const uint64_t now_us = time_us_64();
    scheduler->underrun_active = true;
    scheduler->underrun_since_us = now_us;
    ++scheduler->underrun_count;
    const uint64_t elapsed_offset_us = now_us >= scheduler->playback_start_us
        ? now_us - scheduler->playback_start_us
        : 0u;
    if (scheduler->callbacks.on_underrun != NULL) {
        scheduler->callbacks.on_underrun(
            scheduler->callbacks.user,
            elapsed_offset_us,
            (uint16_t)pico_playback_queue_free_capacity(scheduler->queue));
    }
}

// Peeks the new queue head and either arms a hardware alarm for its deadline
// (still in the future) or leaves the alarm unarmed so task()'s time_us_64()
// polling check picks it up on the very next call (already due). Returns
// false when the queue is empty, either finishing an ended sequence or
// entering an underrun wait for an open streaming sequence.
static bool arm_next(pico_playback_scheduler_t *scheduler) {
    // task() can dispatch the current head event because time_us_64()
    // polling already caught up to its deadline, before that event's own
    // alarm ISR has actually run (e.g. while an IRQ-masking critical section
    // elsewhere delays it by a few microseconds). When that happens this
    // alarm is still armed in the hardware pool; cancel it before arming the
    // next one so its eventual, now-stale firing can never set alarm_fired
    // for a deadline it does not belong to and pull in a later dispatch
    // early. Cancelling an alarm that already fired is a documented no-op.
    if (scheduler->alarm_armed) {
        (void)cancel_alarm(scheduler->alarm_id);
        scheduler->alarm_armed = false;
        atomic_store_explicit(&scheduler->alarm_fired, false, memory_order_relaxed);
    }
    pico_playback_queue_event_t event;
    if (!pico_playback_queue_peek(scheduler->queue, &event)) {
        if (scheduler->sequence_ended) {
            finish(scheduler, PICO_UART_REASON_FINISHED);
        } else {
            begin_underrun(scheduler);
        }
        return false;
    }
    scheduler->waiting_for_event = false;
    scheduler->underrun_active = false;
    scheduler->next_deadline_us = scheduler->playback_start_us + event.offset_us;
    if (time_us_64() < scheduler->next_deadline_us) {
        const alarm_id_t id = add_alarm_at(
            from_us_since_boot(scheduler->next_deadline_us), alarm_isr,
            scheduler, true);
        if (id > 0) {
            scheduler->alarm_id = id;
            scheduler->alarm_armed = true;
        }
        // id <= 0 means the SDK could not arm a slot (or the deadline has
        // since passed): task()'s time_us_64() comparison is the fallback
        // "due" signal either way, so correctness does not depend on this.
    }
    return true;
}

void pico_playback_scheduler_init(
    pico_playback_scheduler_t *scheduler,
    pico_playback_queue_t *queue,
    const pico_playback_scheduler_callbacks_t *callbacks) {
    if (scheduler == NULL) {
        return;
    }
    memset(scheduler, 0, sizeof(*scheduler));
    scheduler->queue = queue;
    if (callbacks != NULL) {
        scheduler->callbacks = *callbacks;
    }
    atomic_init(&scheduler->alarm_fired, false);
}

void pico_playback_scheduler_start(
    pico_playback_scheduler_t *scheduler,
    uint64_t playback_start_us) {
    if (scheduler == NULL || scheduler->queue == NULL || scheduler->running) {
        return;
    }
    scheduler->running = true;
    scheduler->waiting_for_event = false;
    scheduler->underrun_active = false;
    scheduler->playback_start_us = playback_start_us;
    scheduler->next_deadline_us = playback_start_us;
    scheduler->alarm_armed = false;
    atomic_store_explicit(&scheduler->alarm_fired, false, memory_order_relaxed);
    scheduler->retry_active = false;
    scheduler->retry_start_us = 0u;
    scheduler->stall_requested = false;
    scheduler->dispatched_count = 0u;
    scheduler->underrun_count = 0u;
    scheduler->min_lateness_us = 0;
    scheduler->max_lateness_us = 0;
    scheduler->sum_lateness_us = 0;
    scheduler->sample_count = 0u;
    scheduler->samples_truncated = false;
    (void)arm_next(scheduler);
}

void pico_playback_scheduler_reset_sequence(
    pico_playback_scheduler_t *scheduler) {
    if (scheduler == NULL || scheduler->running) {
        return;
    }
    scheduler->sequence_ended = false;
    scheduler->waiting_for_event = false;
    scheduler->underrun_active = false;
}

void pico_playback_scheduler_mark_sequence_ended(
    pico_playback_scheduler_t *scheduler) {
    if (scheduler != NULL) {
        scheduler->sequence_ended = true;
    }
}

void pico_playback_scheduler_stop(pico_playback_scheduler_t *scheduler) {
    if (scheduler == NULL || !scheduler->running) {
        return;
    }
    if (scheduler->alarm_armed) {
        (void)cancel_alarm(scheduler->alarm_id);
        scheduler->alarm_armed = false;
    }
    atomic_store_explicit(&scheduler->alarm_fired, false, memory_order_relaxed);
    finish(scheduler, PICO_UART_REASON_ABORTED);
}

void pico_playback_scheduler_task(pico_playback_scheduler_t *scheduler) {
    if (scheduler == NULL) {
        return;
    }
    while (scheduler->running) {
        if (scheduler->waiting_for_event) {
            if (!arm_next(scheduler)) {
                return;
            }
        }
        const bool fired = atomic_exchange_explicit(
            &scheduler->alarm_fired, false, memory_order_relaxed);
        if (!fired && time_us_64() < scheduler->next_deadline_us) {
            return;
        }
        pico_playback_queue_event_t event;
        if (!pico_playback_queue_peek(scheduler->queue, &event)) {
            if (scheduler->sequence_ended) {
                finish(scheduler, PICO_UART_REASON_FINISHED);
            } else {
                begin_underrun(scheduler);
            }
            return;
        }
        if (scheduler->callbacks.send_report == NULL ||
            !scheduler->callbacks.send_report(
                scheduler->callbacks.user, (const uint8_t *)&event.report,
                event.report_len)) {
            // HID endpoint not ready: retry this same head event next call,
            // mirroring pico_physical_report_dispatch's PASS retry pattern.
            // Do not pop and do not recompute the deadline. The retry is
            // bounded, though: because the head stays queued, the queue never
            // looks empty, so the underrun watchdog cannot fire for this
            // state and an endpoint that never becomes ready again would
            // leave the run PLAYING forever with no end-of-run report.
            const uint64_t retry_now_us = time_us_64();
            if (!scheduler->retry_active) {
                scheduler->retry_active = true;
                scheduler->retry_start_us = retry_now_us;
                return;
            }
            if (retry_now_us >= scheduler->retry_start_us &&
                retry_now_us - scheduler->retry_start_us >=
                    PICO_PLAYBACK_SCHEDULER_HID_RETRY_TIMEOUT_US) {
                abort_stalled_run(scheduler);
            }
            return;
        }
        // Delivered: any previous retry streak is over, so the next event
        // starts its own full timeout window.
        scheduler->retry_active = false;
        const bool queue_was_full =
            pico_playback_queue_free_capacity(scheduler->queue) == 0u;
        (void)pico_playback_queue_pop(scheduler->queue, &event);
        if (queue_was_full && !scheduler->sequence_ended &&
            scheduler->callbacks.on_buffer_available != NULL) {
            scheduler->callbacks.on_buffer_available(scheduler->callbacks.user);
        }
        const uint64_t dispatch_time_us = time_us_64();
        int64_t lateness_us =
            (int64_t)dispatch_time_us - (int64_t)scheduler->next_deadline_us;
        // A HID-not-ready retry above can stall for a very long time without
        // advancing next_deadline_us; clamp before narrowing so an overflow
        // cannot silently wrap into a negative int32_t and corrupt the
        // recorded min/max/percentiles.
        if (lateness_us > INT32_MAX) {
            lateness_us = INT32_MAX;
        } else if (lateness_us < INT32_MIN) {
            lateness_us = INT32_MIN;
        }
        record_lateness(scheduler, (int32_t)lateness_us);
        if (!arm_next(scheduler)) {
            return;  // Queue drained: arm_next() already called finish().
        }
        // If the next deadline has already passed, loop immediately instead
        // of waiting for an alarm, so a late dispatch never shifts later
        // deadlines.
    }
}

bool pico_playback_scheduler_is_running(
    const pico_playback_scheduler_t *scheduler) {
    return scheduler != NULL && scheduler->running;
}

bool pico_playback_scheduler_watchdog_expired(
    const pico_playback_scheduler_t *scheduler, uint64_t now_us) {
    return scheduler != NULL && scheduler->underrun_active &&
           now_us >= scheduler->underrun_since_us &&
           (now_us - scheduler->underrun_since_us) >=
               PICO_PLAYBACK_SCHEDULER_WATCHDOG_TIMEOUT_US;
}

bool pico_playback_scheduler_take_stall_request(
    pico_playback_scheduler_t *scheduler) {
    if (scheduler == NULL || !scheduler->stall_requested) {
        return false;
    }
    scheduler->stall_requested = false;
    return true;
}
