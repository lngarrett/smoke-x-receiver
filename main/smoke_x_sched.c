#include "smoke_x_sched.h"

#include <limits.h>
#include <string.h>

static void reset_slot_tracking(smoke_x_sched_slot_t *slot,
                                uint32_t frequency) {
    memset(slot, 0, sizeof(*slot));
    slot->frequency = frequency;
    slot->period_us = SMOKE_X_SCHED_DEFAULT_PERIOD_US;
}

static bool is_sync_freq(uint32_t freq) {
    return freq == SMOKE_X_SCHED_X4_SYNC_FREQ ||
           freq == SMOKE_X_SCHED_X2_SYNC_FREQ;
}

const char *smoke_x_sched_mode_name(smoke_x_sched_mode_t mode) {
    switch (mode) {
        case SMOKE_X_SCHED_MODE_PAIR_SCAN:
            return "pair_scan";
        case SMOKE_X_SCHED_MODE_PAIR_WAIT:
            return "pair_wait";
        case SMOKE_X_SCHED_MODE_LOCKED_RX:
            return "locked_rx";
        case SMOKE_X_SCHED_MODE_BG_SYNC:
            return "bg_sync";
        case SMOKE_X_SCHED_MODE_ACQUIRE:
            return "acquire";
        case SMOKE_X_SCHED_MODE_PARK:
            return "park";
        default:
            return "idle";
    }
}

void smoke_x_sched_init(smoke_x_sched_t *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->mode = SMOKE_X_SCHED_MODE_IDLE;
    s->target_slot = -1;
    s->bg_sync_enabled = true;
    s->bg_sync_freq = SMOKE_X_SCHED_X4_SYNC_FREQ;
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

static uint32_t step_bg_sync_freq(smoke_x_sched_t *s, int64_t now_us,
                                  int64_t *next_toggle_out) {
    if (s->bg_sync_last_toggle_us == 0) {
        s->bg_sync_last_toggle_us = now_us;
        s->bg_sync_freq = SMOKE_X_SCHED_X4_SYNC_FREQ;
    } else if (now_us - s->bg_sync_last_toggle_us >=
               SMOKE_X_SCHED_SYNC_STEP_US) {
        s->bg_sync_freq = (s->bg_sync_freq == SMOKE_X_SCHED_X4_SYNC_FREQ)
                              ? SMOKE_X_SCHED_X2_SYNC_FREQ
                              : SMOKE_X_SCHED_X4_SYNC_FREQ;
        s->bg_sync_last_toggle_us = now_us;
    }
    if (next_toggle_out) {
        int64_t rem = SMOKE_X_SCHED_SYNC_STEP_US -
                      (now_us - s->bg_sync_last_toggle_us);
        if (rem < 100000LL) rem = 100000LL;
        *next_toggle_out = rem;
    }
    return s->bg_sync_freq;
}

/* Advance cursor across ACQUIRING slots. Returns slot index, or -1 if none are
   acquiring. When a dwell finishes and bg_sync_enabled is true, sets
   bg_sync_in_acq_slot so we insert one brief 915/920 MHz sync check before
   moving on. */
static int select_acquiring_slot(smoke_x_sched_t *s) {
    if (s->count == 0) return -1;

    if (s->acq_cursor < s->count && !s->slots[s->acq_cursor].locked) {
        if (s->slots[s->acq_cursor].acq_listened_us <
            SMOKE_X_SCHED_ACQ_DWELL_US) {
            return (int)s->acq_cursor;
        }
        /* Dwell exhausted: rotate cursor to next acquiring slot and trigger a
           short background SYNC window if enabled. */
        uint32_t prev_freq = s->slots[s->acq_cursor].frequency;
        s->slots[s->acq_cursor].acq_listened_us = 0;
        for (size_t step = 1; step <= s->count; step++) {
            size_t cand = (s->acq_cursor + step) % s->count;
            if (!s->slots[cand].locked &&
                s->slots[cand].frequency != prev_freq) {
                s->acq_cursor = cand;
                s->slots[cand].acq_listened_us = 0;
                break;
            }
        }
        if (s->bg_sync_enabled) {
            s->bg_sync_in_acq_slot = true;
            s->bg_sync_listened_us = 0;
            s->bg_sync_last_toggle_us = 0;
        }
        return (int)s->acq_cursor;
    }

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
        .mode = SMOKE_X_SCHED_MODE_IDLE,
        .target_slot = -1,
    };
    if (!s) return dec;

    int64_t elapsed_us = 0;
    if (s->last_step_us > 0 && now_us > s->last_step_us) {
        elapsed_us = now_us - s->last_step_us;
    }
    s->last_step_us = now_us;

    /* --- 1. Pairing overlay (manual scan or active SYNC->DATA handshake) --- */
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
            s->mode = SMOKE_X_SCHED_MODE_PAIR_WAIT;
            s->target_slot = -1;
            dec.target_freq = s->pair_pending_freq;
            dec.mode = s->mode;
            dec.target_slot = -1;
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
            s->mode = SMOKE_X_SCHED_MODE_PAIR_SCAN;
            s->target_slot = -1;
            dec.target_freq = s->pair_scan_freq;
            dec.mode = s->mode;
            dec.target_slot = -1;
            int64_t next_toggle = SMOKE_X_SCHED_SYNC_STEP_US -
                                  (now_us - s->pair_last_toggle_us);
            if (next_toggle < 100000LL) next_toggle = 100000LL;
            dec.wake_in_us = next_toggle;
            return dec;
        }
    }

    /* --- 2. Normal scheduling (N >= 1) --- */
    if (s->count == 0) {
        s->mode = SMOKE_X_SCHED_MODE_IDLE;
        s->target_slot = -1;
        return dec;
    }

    /* Account elapsed listen time on current_freq. */
    if (elapsed_us > 0 && s->current_freq != 0) {
        if (s->bg_sync_in_acq_slot && is_sync_freq(s->current_freq)) {
            s->bg_sync_listened_us += elapsed_us;
            if (s->bg_sync_listened_us >= SMOKE_X_SCHED_BG_SYNC_WINDOW_US) {
                s->bg_sync_in_acq_slot = false;
                s->bg_sync_listened_us = 0;
            }
        } else {
            for (size_t i = 0; i < s->count; i++) {
                if (!s->slots[i].locked &&
                    s->slots[i].frequency == s->current_freq) {
                    s->slots[i].acq_listened_us += elapsed_us;
                }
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

    /* Priority 1: Any locked slot currently inside [next - LEAD, next + TAIL]. */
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
        s->mode = SMOKE_X_SCHED_MODE_LOCKED_RX;
        s->target_slot = due_idx;
        dec.target_freq = slot->frequency;
        dec.mode = s->mode;
        dec.target_slot = due_idx;
        int64_t until_tail =
            (slot->next_rx_us + SMOKE_X_SCHED_TAIL_US) - now_us;
        if (until_tail < 100000LL) until_tail = 100000LL;
        dec.wake_in_us = until_tail < 500000LL ? until_tail : 500000LL;
        return dec;
    }

    /* Find the earliest upcoming locked arrival window for preemption. */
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

    /* Priority 2: Brief background SYNC window interleaved between acquiring
       sweeps (preempted cleanly by any locked unit). */
    if (s->bg_sync_enabled && s->bg_sync_in_acq_slot) {
        int64_t next_toggle = 0;
        uint32_t f = step_bg_sync_freq(s, now_us, &next_toggle);
        s->current_freq = f;
        s->mode = SMOKE_X_SCHED_MODE_BG_SYNC;
        s->target_slot = -1;
        dec.target_freq = f;
        dec.mode = s->mode;
        dec.target_slot = -1;

        int64_t rem_bg =
            SMOKE_X_SCHED_BG_SYNC_WINDOW_US - s->bg_sync_listened_us;
        int64_t wake = next_toggle < rem_bg ? next_toggle : rem_bg;
        if (earliest_lead_us != INT64_MAX) {
            int64_t until_lead = earliest_lead_us - now_us;
            if (until_lead < wake) wake = until_lead;
        }
        if (wake < 100000LL) wake = 100000LL;
        if (wake > 1000000LL) wake = 1000000LL;
        dec.wake_in_us = wake;
        return dec;
    }

    /* Priority 3: Fill idle time with an acquiring slot (if any). */
    int acq_idx = select_acquiring_slot(s);
    if (s->bg_sync_enabled && s->bg_sync_in_acq_slot) {
        /* select_acquiring_slot just finished a dwell and requested a sync
           check; enter it immediately so we don't wait an extra tick. */
        int64_t next_toggle = 0;
        uint32_t f = step_bg_sync_freq(s, now_us, &next_toggle);
        s->current_freq = f;
        s->mode = SMOKE_X_SCHED_MODE_BG_SYNC;
        s->target_slot = -1;
        dec.target_freq = f;
        dec.mode = s->mode;
        dec.target_slot = -1;
        int64_t wake = next_toggle;
        if (earliest_lead_us != INT64_MAX) {
            int64_t until_lead = earliest_lead_us - now_us;
            if (until_lead < wake) wake = until_lead;
        }
        if (wake < 100000LL) wake = 100000LL;
        if (wake > 1000000LL) wake = 1000000LL;
        dec.wake_in_us = wake;
        return dec;
    }

    if (acq_idx >= 0) {
        const smoke_x_sched_slot_t *slot = &s->slots[acq_idx];
        s->current_freq = slot->frequency;
        s->mode = SMOKE_X_SCHED_MODE_ACQUIRE;
        s->target_slot = acq_idx;
        dec.target_freq = slot->frequency;
        dec.mode = s->mode;
        dec.target_slot = acq_idx;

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

    /* Priority 4: All paired units are LOCKED and none are due right now.
       Use this free idle gap to listen on 915 / 920 MHz so holding SYNC on any
       new Smoke X base auto-enrolls it in ~5-10 seconds without touching the UI. */
    if (s->bg_sync_enabled && s->count < SMOKE_X_MAX_DEVICES) {
        int64_t next_toggle = 0;
        uint32_t f = step_bg_sync_freq(s, now_us, &next_toggle);
        s->current_freq = f;
        s->mode = SMOKE_X_SCHED_MODE_BG_SYNC;
        s->target_slot = -1;
        dec.target_freq = f;
        dec.mode = s->mode;
        dec.target_slot = -1;

        int64_t wake = next_toggle;
        if (earliest_lead_us != INT64_MAX) {
            int64_t until_lead = earliest_lead_us - now_us;
            if (until_lead < wake) wake = until_lead;
        }
        if (wake < 100000LL) wake = 100000LL;
        if (wake > 1000000LL) wake = 1000000LL;
        dec.wake_in_us = wake;
        return dec;
    }

    /* Table full or bg_sync disabled: pre-park on the next due unit. */
    if (next_locked_idx >= 0) {
        const smoke_x_sched_slot_t *slot = &s->slots[next_locked_idx];
        s->current_freq = slot->frequency;
        s->mode = SMOKE_X_SCHED_MODE_PARK;
        s->target_slot = next_locked_idx;
        dec.target_freq = slot->frequency;
        dec.mode = s->mode;
        dec.target_slot = next_locked_idx;
        int64_t until_lead = earliest_lead_us - now_us;
        if (until_lead < 100000LL) until_lead = 100000LL;
        dec.wake_in_us = until_lead < 1000000LL ? until_lead : 1000000LL;
        return dec;
    }

    return dec;
}
