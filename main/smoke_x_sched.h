#ifndef SMOKE_X_SCHED_H
#define SMOKE_X_SCHED_H

/*
 * Pure-C multi-unit LoRa frequency scheduler for ThermoWorks Smoke X2/X4.
 *
 * Each Smoke X base transmits a ~350 ms packet every ~30.3 s on its own
 * 902-928 MHz channel, while the SX126x/SX127x retunes in ~1-2 ms.
 *
 * Scheduling strategy:
 * - N == 1 paired unit: park permanently on that unit's frequency (zero hops).
 * - N >= 2 paired units:
 *   - LOCKED units (heard within the last 3 periods) get tuned right before
 *     their predicted arrival window [next_rx - LEAD, next_rx + TAIL]. As soon
 *     as a packet arrives, the unit's phase re-anchors and the radio is freed
 *     immediately for other channels.
 *   - ACQUIRING units (never heard since boot, or silent > 3 periods) fill the
 *     idle gaps between LOCKED windows, rotating after a full ACQ_DWELL (34 s)
 *     of cumulative listening so powered-off units never starve active cooks
 *     and newly powered-on units lock within ~1 period.
 *   - Units sharing a frequency are served together; incoming packets are
 *     demuxed by device_id in smoke_x.c.
 * - Pairing mode overlays normal scheduling without erasing existing units:
 *   alternates 915 / 920 MHz every 3.3 s, pauses on the synced unit's channel
 *   for its first state packet, and auto-expires back to normal operation if
 *   existing units are paired.
 *
 * No ESP-IDF dependencies — tested deterministically on the host.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "smoke_x_types.h"

#define SMOKE_X_SCHED_X2_SYNC_FREQ 920000000U
#define SMOKE_X_SCHED_X4_SYNC_FREQ 915000000U

#define SMOKE_X_SCHED_DEFAULT_PERIOD_US 30300000LL
#define SMOKE_X_SCHED_MIN_PERIOD_US 28000000LL
#define SMOKE_X_SCHED_MAX_PERIOD_US 33000000LL
#define SMOKE_X_SCHED_LEAD_US 2500000LL
#define SMOKE_X_SCHED_TAIL_US 4000000LL
#define SMOKE_X_SCHED_LOCK_LOSS_MISSES 3
#define SMOKE_X_SCHED_ACQ_DWELL_US 32000000LL
#define SMOKE_X_SCHED_SYNC_STEP_US 3300000LL
#define SMOKE_X_SCHED_BG_SYNC_WINDOW_US 7000000LL
#define SMOKE_X_SCHED_PAIR_TIMEOUT_US 120000000LL
#define SMOKE_X_SCHED_PAIR_DATA_TIMEOUT_US 45000000LL

typedef enum {
    SMOKE_X_PAIR_IDLE = 0,
    SMOKE_X_PAIR_SCANNING,
    SMOKE_X_PAIR_WAIT_DATA,
} smoke_x_pair_state_t;

typedef enum {
    SMOKE_X_SCHED_MODE_IDLE = 0,
    SMOKE_X_SCHED_MODE_PAIR_SCAN,
    SMOKE_X_SCHED_MODE_PAIR_WAIT,
    SMOKE_X_SCHED_MODE_LOCKED_RX,
    SMOKE_X_SCHED_MODE_BG_SYNC,
    SMOKE_X_SCHED_MODE_ACQUIRE,
    SMOKE_X_SCHED_MODE_PARK,
} smoke_x_sched_mode_t;

typedef struct {
    uint32_t frequency;
    bool locked;
    int64_t last_rx_us;
    int64_t period_us;
    int64_t next_rx_us;
    uint8_t consecutive_misses;
    int64_t acq_listened_us;
} smoke_x_sched_slot_t;

typedef struct {
    smoke_x_sched_slot_t slots[SMOKE_X_MAX_DEVICES];
    size_t count;

    uint32_t current_freq;
    smoke_x_sched_mode_t mode;
    int target_slot;
    int64_t last_step_us;
    size_t acq_cursor;

    /* Background SYNC listening during idle gaps so holding SYNC on any new
       Smoke X base auto-enrolls it without touching the Web UI. */
    bool bg_sync_enabled;
    bool bg_sync_in_acq_slot;
    int64_t bg_sync_listened_us;
    int64_t bg_sync_last_toggle_us;
    uint32_t bg_sync_freq;

    smoke_x_pair_state_t pair_state;
    int64_t pair_started_us;
    int64_t pair_last_toggle_us;
    uint32_t pair_scan_freq;
    uint32_t pair_pending_freq;
    char pair_pending_id[SMOKE_X_DEVICE_ID_LEN];
} smoke_x_sched_t;

typedef struct {
    uint32_t target_freq; /* 0 if nothing to tune */
    int64_t wake_in_us;   /* recommended sleep before next step */
    bool pair_timed_out;  /* true on the step that auto-ended pairing */
    smoke_x_sched_mode_t mode;
    int target_slot;      /* paired slot index, or -1 if none */
} smoke_x_sched_decision_t;

const char *smoke_x_sched_mode_name(smoke_x_sched_mode_t mode);

void smoke_x_sched_init(smoke_x_sched_t *s);

/* Add a paired device slot; returns slot index [0..count-1] or -1 if full. */
int smoke_x_sched_add_slot(smoke_x_sched_t *s, uint32_t frequency);

/* Update an existing slot's frequency (e.g. re-paired same device_id). */
int smoke_x_sched_update_slot(smoke_x_sched_t *s, size_t idx,
                              uint32_t frequency);

/* Remove a slot and compact the array to match smoke_x.c's device table. */
int smoke_x_sched_remove_slot(smoke_x_sched_t *s, size_t idx);

/* Record a valid state packet reception for slot `idx` at timestamp `now_us`. */
void smoke_x_sched_on_rx(smoke_x_sched_t *s, size_t idx, int64_t now_us);

/* Non-destructive pairing mode controls. */
void smoke_x_sched_start_pairing(smoke_x_sched_t *s, int64_t now_us);
void smoke_x_sched_on_sync(smoke_x_sched_t *s, const char *device_id,
                           uint32_t frequency, int64_t now_us);
void smoke_x_sched_finish_pairing(smoke_x_sched_t *s);

/* Compute the desired LoRa frequency and next wakeup interval at `now_us`. */
smoke_x_sched_decision_t smoke_x_sched_step(smoke_x_sched_t *s, int64_t now_us);

#endif
