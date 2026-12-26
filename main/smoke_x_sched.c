#include "smoke_x_sched.h"

#include <limits.h>
#include <string.h>

static void reset_slot_tracking(smoke_x_sched_slot_t *slot,
                                uint32_t frequency) {
    memset(slot, 0, sizeof(*slot));
    slot->frequency = frequency;
    slot->period_us = SMOKE_X_SCHED_DEFAULT_PERIOD_US;
}

void smoke_x_sched_init(smoke_x_sched_t *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->pair_state = SMOKE_X_PAIR_IDLE;
    s->pair_scan_freq = SMOKE_X_SCHED_X4_SYNC_FREQ;
}

int smoke_x_sched_add_slot(smoke_x_sched_t *s, uint32_t frequency) {
    if (!s || s->count >= SMOKE_X_MAX_DEVICES || frequency == 0) return -1;
    size_t idx = s->count++;
    reset_slot_tracking(&s->slots[idx], frequency);
    return (int)idx;
}

int smoke_x_sched_update_slot(smoke_x_sched_t *s, size_t idx,
                              uint32_t frequency) {
    if (!s || idx >= s->count || frequency == 0) return -1;
    reset_slot_tracking(&s->slots[idx], frequency);
    return 0;
}

int smoke_x_sched_remove_slot(smoke_x_sched_t *s, size_t idx) {
    if (!s || idx >= s->count) return -1;
    for (size_t i = idx + 1; i < s->count; i++) {
        s->slots[i - 1] = s->slots[i];
    }
    s->count--;
    memset(&s->slots[s->count], 0, sizeof(s->slots[0]));
    if (s->count == 0) {
        s->acq_cursor = 0;
    } else if (s->acq_cursor >= s->count) {
        s->acq_cursor = 0;
    }
    return 0;
}

void smoke_x_sched_on_rx(smoke_x_sched_t *s, size_t idx, int64_t now_us) {
    if (!s || idx >= s->count) return;
    smoke_x_sched_slot_t *slot = &s->slots[idx];

    if (slot->last_rx_us > 0 && now_us > slot->last_rx_us) {
        int64_t dt = now_us - slot->last_rx_us;
        if (dt >= SMOKE_X_SCHED_MIN_PERIOD_US &&
            dt <= SMOKE_X_SCHED_MAX_PERIOD_US) {
            slot->period_us = (slot->period_us * 3 + dt) / 4;
        } else if (dt >= 2 * SMOKE_X_SCHED_MIN_PERIOD_US &&
                   dt <= 2 * SMOKE_X_SCHED_MAX_PERIOD_US) {
            int64_t half = dt / 2;
            slot->period_us = (slot->period_us * 3 + half) / 4;
        }
    }

    slot->last_rx_us = now_us;
    slot->locked = true;
    slot->consecutive_misses = 0;
    slot->next_rx_us = now_us + slot->period_us;
    slot->acq_listened_us = 0;
}

void smoke_x_sched_start_pairing(smoke_x_sched_t *s, int64_t now_us) {
    if (!s) return;
    s->pair_state = SMOKE_X_PAIR_SCANNING;
    s->pair_started_us = now_us;
    s->pair_last_toggle_us = now_us;
    s->pair_scan_freq = SMOKE_X_SCHED_X4_SYNC_FREQ;
    s->pair_pending_freq = 0;
    s->pair_pending_id[0] = '\0';
}

void smoke_x_sched_on_sync(smoke_x_sched_t *s, const char *device_id,
                           uint32_t frequency, int64_t now_us) {
    if (!s || !device_id || frequency == 0) return;
    s->pair_state = SMOKE_X_PAIR_WAIT_DATA;
    s->pair_started_us = now_us;
    s->pair_pending_freq = frequency;
    strncpy(s->pair_pending_id, device_id, SMOKE_X_DEVICE_ID_LEN - 1);
    s->pair_pending_id[SMOKE_X_DEVICE_ID_LEN - 1] = '\0';
}

void smoke_x_sched_finish_pairing(smoke_x_sched_t *s) {
    if (!s) return;
    s->pair_state = SMOKE_X_PAIR_IDLE;
    s->pair_pending_freq = 0;
    s->pair_pending_id[0] = '\0';
}

/* Advance cursor to the next ACQUIRING slot (preferring a distinct frequency).
   Returns index or -1 if no slots are acquiring. */
static int select_acquiring_slot(smoke_x_sched_t *s) {
    if (s->count == 0) return -1;

    /* Check if current cursor is acquiring and still has dwell budget left. */
    if (s->acq_cursor < s->count && !s->slots[s->acq_cursor].locked) {
        if (s->slots[s->acq_cursor].acq_listened_us <
            SMOKE_X_SCHED_ACQ_DWELL_US) {
            return (int)s->acq_cursor;
        }
        /* Budget exhausted — rotate to a different acquiring frequency if one
           exists, otherwise reset dwell and stay on this one. */
        uint32_t prev_freq = s->slots[s->acq_cursor].frequency;
        for (size_t step = 1; step <= s->count; step++) {
            size_t cand = (s->acq_cursor + step) % s->count;
            if (!s->slots[cand].locked &&
                s->slots[cand].frequency != prev_freq) {
                s->acq_cursor = cand;
                s->slots[cand].acq_listened_us = 0;
                return (int)cand;
            }
        }
        s->slots[s->acq_cursor].acq_listened_us = 0;
        return (int)s->acq_cursor;
    }

    /* Current cursor is locked; find the next acquiring slot. */
    for (size_t step = 1; step <= s->count; step++) {
        size_t cand = (s->acq_cursor + step) % s->count;
        if (!s->slots[cand].locked) {
            s->acq_cursor = cand;
            s->slots[cand].acq_listened_us = 0;
            return (int)cand;
        }
    }

    return -1;
}

smoke_x_sched_decision_t smoke_x_sched_step(smoke_x_sched_t *s,
                                            int64_t now_us) {
    smoke_x_sched_decision_t dec = {
        .target_freq = 0,
        .wake_in_us = 1000000LL,
        .pair_timed_out = false,
    };
    if (!s) return dec;

    int64_t elapsed_us = 0;
    if (s->last_step_us > 0 && now_us > s->last_step_us) {
        elapsed_us = now_us - s->last_step_us;
    }
    s->last_step_us = now_us;

    /* --- 1. Pairing overlay --- */
    if (s->pair_state == SMOKE_X_PAIR_WAIT_DATA) {
        if (now_us - s->pair_started_us >= SMOKE_X_SCHED_PAIR_DATA_TIMEOUT_US) {
            if (s->count > 0) {
                smoke_x_sched_finish_pairing(s);
                dec.pair_timed_out = true;
            } else {
                smoke_x_sched_start_pairing(s, now_us);
            }
        } else {
            s->current_freq = s->pair_pending_freq;
            dec.target_freq = s->pair_pending_freq;
            int64_t rem = SMOKE_X_SCHED_PAIR_DATA_TIMEOUT_US -
                          (now_us - s->pair_started_us);
            dec.wake_in_us = rem < 1000000LL ? rem : 1000000LL;
            if (dec.wake_in_us < 100000LL) dec.wake_in_us = 100000LL;
            return dec;
        }
    }

    if (s->pair_state == SMOKE_X_PAIR_SCANNING) {
        if (s->count > 0 &&
            now_us - s->pair_started_us >= SMOKE_X_SCHED_PAIR_TIMEOUT_US) {
            smoke_x_sched_finish_pairing(s);
            dec.pair_timed_out = true;
        } else {
            if (now_us - s->pair_last_toggle_us >=
                SMOKE_X_SCHED_SYNC_STEP_US) {
                s->pair_scan_freq =
                    (s->pair_scan_freq == SMOKE_X_SCHED_X4_SYNC_FREQ)
                        ? SMOKE_X_SCHED_X2_SYNC_FREQ
                        : SMOKE_X_SCHED_X4_SYNC_FREQ;
                s->pair_last_toggle_us = now_us;
            }
            s->current_freq = s->pair_scan_freq;
            dec.target_freq = s->pair_scan_freq;
            int64_t next_toggle = SMOKE_X_SCHED_SYNC_STEP_US -
                                  (now_us - s->pair_last_toggle_us);
            if (next_toggle < 100000LL) next_toggle = 100000LL;
            dec.wake_in_us = next_toggle;
            return dec;
        }
    }

    /* --- 2. Normal scheduling --- */
    if (s->count == 0) {
        return dec;
    }

    if (s->count == 1) {
        s->current_freq = s->slots[0].frequency;
        dec.target_freq = s->slots[0].frequency;
        dec.wake_in_us = 1000000LL;
        return dec;
    }

    /* Account elapsed listen time for any acquiring slot on current_freq. */
    if (elapsed_us > 0 && s->current_freq != 0) {
        for (size_t i = 0; i < s->count; i++) {
            if (!s->slots[i].locked &&
                s->slots[i].frequency == s->current_freq) {
                s->slots[i].acq_listened_us += elapsed_us;
            }
        }
    }

    /* Advance any locked slot whose arrival window has expired. */
    for (size_t i = 0; i < s->count; i++) {
        smoke_x_sched_slot_t *slot = &s->slots[i];
        while (slot->locked &&
               now_us > slot->next_rx_us + SMOKE_X_SCHED_TAIL_US) {
            slot->consecutive_misses++;
            if (slot->consecutive_misses >= SMOKE_X_SCHED_LOCK_LOSS_MISSES) {
                slot->locked = false;
                slot->acq_listened_us = 0;
                break;
            }
            slot->next_rx_us += slot->period_us;
        }
    }

    /* Check for any locked slot currently inside its [next - LEAD, next + TAIL]
       arrival window. Pick the earliest deadline (tie-break: oldest last_rx). */
    int due_idx = -1;
    for (size_t i = 0; i < s->count; i++) {
        const smoke_x_sched_slot_t *slot = &s->slots[i];
        if (!slot->locked) continue;
        if (now_us >= slot->next_rx_us - SMOKE_X_SCHED_LEAD_US) {
            if (due_idx < 0 ||
                slot->next_rx_us < s->slots[due_idx].next_rx_us ||
                (slot->next_rx_us == s->slots[due_idx].next_rx_us &&
                 slot->last_rx_us < s->slots[due_idx].last_rx_us)) {
                due_idx = (int)i;
            }
        }
    }

    if (due_idx >= 0) {
        const smoke_x_sched_slot_t *slot = &s->slots[due_idx];
        s->current_freq = slot->frequency;
        dec.target_freq = slot->frequency;
        int64_t until_tail =
            (slot->next_rx_us + SMOKE_X_SCHED_TAIL_US) - now_us;
        if (until_tail < 100000LL) until_tail = 100000LL;
        dec.wake_in_us = until_tail < 500000LL ? until_tail : 500000LL;
        return dec;
    }

    /* Find the earliest upcoming locked arrival window. */
    int next_locked_idx = -1;
    int64_t earliest_lead_us = INT64_MAX;
    for (size_t i = 0; i < s->count; i++) {
        const smoke_x_sched_slot_t *slot = &s->slots[i];
        if (!slot->locked) continue;
        int64_t lead = slot->next_rx_us - SMOKE_X_SCHED_LEAD_US;
        if (lead < earliest_lead_us) {
            earliest_lead_us = lead;
            next_locked_idx = (int)i;
        }
    }

    /* Fill idle time with an acquiring slot (if any), preempting cleanly at
       earliest_lead_us. */
    int acq_idx = select_acquiring_slot(s);
    if (acq_idx >= 0) {
        const smoke_x_sched_slot_t *slot = &s->slots[acq_idx];
        s->current_freq = slot->frequency;
        dec.target_freq = slot->frequency;

        int64_t rem_dwell =
            SMOKE_X_SCHED_ACQ_DWELL_US - slot->acq_listened_us;
        if (rem_dwell < 100000LL) rem_dwell = 100000LL;
        int64_t wake = rem_dwell;
        if (earliest_lead_us != INT64_MAX) {
            int64_t until_lead = earliest_lead_us - now_us;
            if (until_lead < wake) wake = until_lead;
        }
        if (wake < 100000LL) wake = 100000LL;
        if (wake > 1000000LL) wake = 1000000LL;
        dec.wake_in_us = wake;
        return dec;
    }

    /* All units are locked and none are due yet: pre-park on the next due
       unit's frequency so we catch any early/button-triggered packet. */
    if (next_locked_idx >= 0) {
        const smoke_x_sched_slot_t *slot = &s->slots[next_locked_idx];
        s->current_freq = slot->frequency;
        dec.target_freq = slot->frequency;
        int64_t until_lead = earliest_lead_us - now_us;
        if (until_lead < 100000LL) until_lead = 100000LL;
        dec.wake_in_us = until_lead < 1000000LL ? until_lead : 1000000LL;
        return dec;
    }

    return dec;
}
