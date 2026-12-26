/*
 * Host-only deterministic tests for the multi-unit Smoke X LoRa scheduler.
 * Simulates 1, 2, 4, and 8 Smoke X transmitters with realistic ~30.3 s periods,
 * crystal drift, powered-off units, shared frequencies, and add-unit pairing.
 */

#include "smoke_x_sched.h"

#include <stdio.h>
#include <string.h>

static int g_pass;
static int g_fail;

#define EXPECT(cond)                                                          \
    do {                                                                      \
        if (cond) {                                                           \
            g_pass++;                                                         \
        } else {                                                              \
            g_fail++;                                                         \
            fprintf(stderr, "  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                     \
    } while (0)

#define RUN(name)                                                       \
    do {                                                                \
        printf("== %s ==\n", #name);                                    \
        int before_fail = g_fail;                                       \
        name();                                                         \
        printf("   %s\n", g_fail == before_fail ? "ok" : "FAILED");     \
    } while (0)

typedef struct {
    uint32_t freq;
    int64_t period_us;
    int64_t next_tx_us;
    bool online;
    int tx_count;
    int rx_count;
} sim_unit_t;

/* Advance simulated world in 100 ms steps from start_us to end_us. */
static void run_sim(smoke_x_sched_t *s, sim_unit_t *u, size_t n,
                    int64_t start_us, int64_t end_us) {
    const int64_t tick_us = 100000LL; /* 100 ms */
    uint32_t tuned_freq = 0;

    for (int64_t now = start_us; now < end_us; now += tick_us) {
        smoke_x_sched_decision_t dec = smoke_x_sched_step(s, now);
        tuned_freq = dec.target_freq;

        for (size_t i = 0; i < n; i++) {
            if (!u[i].online) continue;
            if (now >= u[i].next_tx_us) {
                u[i].tx_count++;
                if (tuned_freq == u[i].freq) {
                    u[i].rx_count++;
                    smoke_x_sched_on_rx(s, i, now);
                }
                u[i].next_tx_us += u[i].period_us;
            }
        }
    }
}

static void test_single_unit_bg_sync_preserves_100pct_capture(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    EXPECT(smoke_x_sched_add_slot(&s, 925000000U) == 0);

    sim_unit_t u[1] = {
        {.freq = 925000000U, .period_us = 30300000LL, .next_tx_us = 3000000LL, .online = true},
    };
    bool saw_x4_sync = false;
    bool saw_x2_sync = false;

    for (int64_t now = 0; now < 180000000LL; now += 100000LL) {
        smoke_x_sched_decision_t dec = smoke_x_sched_step(&s, now);
        if (dec.target_freq == SMOKE_X_SCHED_X4_SYNC_FREQ) saw_x4_sync = true;
        if (dec.target_freq == SMOKE_X_SCHED_X2_SYNC_FREQ) saw_x2_sync = true;
        if (now >= u[0].next_tx_us) {
            u[0].tx_count++;
            if (dec.target_freq == u[0].freq) {
                u[0].rx_count++;
                smoke_x_sched_on_rx(&s, 0, now);
            }
            u[0].next_tx_us += u[0].period_us;
        }
    }

    EXPECT(s.slots[0].locked);
    EXPECT(u[0].rx_count == u[0].tx_count);
    EXPECT(saw_x4_sync);
    EXPECT(saw_x2_sync);
}

static void test_offline_unit_still_visits_bg_sync_within_60s(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    EXPECT(smoke_x_sched_add_slot(&s, 925000000U) == 0);

    int64_t first_x4_sync = -1;
    int64_t first_x2_sync = -1;
    for (int64_t now = 0; now < 60000000LL; now += 100000LL) {
        smoke_x_sched_decision_t dec = smoke_x_sched_step(&s, now);
        if (first_x4_sync < 0 && dec.target_freq == SMOKE_X_SCHED_X4_SYNC_FREQ) {
            first_x4_sync = now;
        }
        if (first_x2_sync < 0 && dec.target_freq == SMOKE_X_SCHED_X2_SYNC_FREQ) {
            first_x2_sync = now;
        }
    }
    /* Must hit both 915 and 920 MHz well inside a Smoke X base's 60s SYNC window */
    EXPECT(first_x4_sync >= 0 && first_x4_sync < 40000000LL);
    EXPECT(first_x2_sync >= 0 && first_x2_sync < 45000000LL);
}

static void test_two_units_phase_lock_with_drift(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    smoke_x_sched_add_slot(&s, 925000000U);
    smoke_x_sched_add_slot(&s, 912500000U);

    sim_unit_t u[2] = {
        {.freq = 925000000U, .period_us = 30250000LL, .next_tx_us = 5000000LL, .online = true},
        {.freq = 912500000U, .period_us = 30350000LL, .next_tx_us = 19000000LL, .online = true},
    };

    /* 30 minutes of simulated cooking */
    run_sim(&s, u, 2, 0, 1800000000LL);

    EXPECT(s.slots[0].locked);
    EXPECT(s.slots[1].locked);
    /* Both units should catch >= 92% of packets even across drift crossings. */
    EXPECT(u[0].rx_count * 100 >= u[0].tx_count * 92);
    EXPECT(u[1].rx_count * 100 >= u[1].tx_count * 92);
}

static void test_offline_second_unit_never_starves_active_unit(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    smoke_x_sched_add_slot(&s, 925000000U);
    smoke_x_sched_add_slot(&s, 912500000U);

    sim_unit_t u[2] = {
        {.freq = 925000000U, .period_us = 30300000LL, .next_tx_us = 3000000LL, .online = true},
        {.freq = 912500000U, .period_us = 30300000LL, .next_tx_us = 310000000LL, .online = false},
    };

    /* First 5 minutes: Unit 2 is OFF in a drawer. Unit 1 must get 100%. */
    run_sim(&s, u, 2, 0, 300000000LL);
    EXPECT(s.slots[0].locked);
    EXPECT(!s.slots[1].locked);
    EXPECT(u[0].rx_count == u[0].tx_count);

    /* Now turn Unit 2 ON at t=300s (first tx at t=310s). Within 60s it must
       lock AND Unit 1 must still not miss a single packet. */
    u[1].online = true;
    int u0_tx_before = u[0].tx_count;
    int u0_rx_before = u[0].rx_count;
    run_sim(&s, u, 2, 300000000LL, 360000000LL);
    EXPECT(s.slots[0].locked);
    EXPECT(s.slots[1].locked);
    EXPECT(u[1].rx_count >= 1);
    EXPECT((u[0].rx_count - u0_rx_before) == (u[0].tx_count - u0_tx_before));
}

static void test_six_units_all_online(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    sim_unit_t u[6];
    for (size_t i = 0; i < 6; i++) {
        uint32_t f = 905000000U + (uint32_t)i * 3000000U;
        smoke_x_sched_add_slot(&s, f);
        u[i].freq = f;
        u[i].period_us = 30300000LL;
        /* Staggered every 5 s */
        u[i].next_tx_us = (int64_t)(i + 1) * 5000000LL;
        u[i].online = true;
        u[i].tx_count = 0;
        u[i].rx_count = 0;
    }

    /* Warm up 5 minutes so all 6 acquire, then measure 15 minutes steady state */
    run_sim(&s, u, 6, 0, 300000000LL);
    for (size_t i = 0; i < 6; i++) {
        EXPECT(s.slots[i].locked);
        u[i].tx_count = 0;
        u[i].rx_count = 0;
    }

    run_sim(&s, u, 6, 300000000LL, 1200000000LL);
    for (size_t i = 0; i < 6; i++) {
        EXPECT(u[i].rx_count == u[i].tx_count);
    }
}

static void test_shared_frequency_units(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    smoke_x_sched_add_slot(&s, 925000000U);
    smoke_x_sched_add_slot(&s, 925000000U);

    sim_unit_t u[2] = {
        {.freq = 925000000U, .period_us = 30300000LL, .next_tx_us = 4000000LL, .online = true},
        {.freq = 925000000U, .period_us = 30300000LL, .next_tx_us = 18000000LL, .online = true},
    };
    run_sim(&s, u, 2, 0, 300000000LL);
    EXPECT(u[0].rx_count == u[0].tx_count);
    EXPECT(u[1].rx_count == u[1].tx_count);
}

static void test_add_unit_pairing_and_timeout(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    smoke_x_sched_add_slot(&s, 925000000U);

    /* Start non-destructive add-unit pairing */
    smoke_x_sched_start_pairing(&s, 1000000LL);
    smoke_x_sched_decision_t d1 = smoke_x_sched_step(&s, 1000000LL);
    EXPECT(d1.target_freq == SMOKE_X_SCHED_X4_SYNC_FREQ);
    EXPECT(d1.mode == SMOKE_X_SCHED_MODE_PAIR_SCAN);
    EXPECT(strcmp(smoke_x_sched_mode_name(d1.mode), "pair_scan") == 0);
    EXPECT(!d1.pair_timed_out);

    /* After 3.3 s, toggles to X2 sync freq */
    smoke_x_sched_decision_t d2 = smoke_x_sched_step(&s, 4500000LL);
    EXPECT(d2.target_freq == SMOKE_X_SCHED_X2_SYNC_FREQ);
    EXPECT(d2.mode == SMOKE_X_SCHED_MODE_PAIR_SCAN);

    /* After 120 s with no sync, auto-returns to existing paired unit */
    smoke_x_sched_decision_t d3 = smoke_x_sched_step(&s, 122000000LL);
    EXPECT(d3.pair_timed_out);
    EXPECT(s.pair_state == SMOKE_X_PAIR_IDLE);
    EXPECT(d3.target_freq == 925000000U);
    EXPECT(d3.mode == SMOKE_X_SCHED_MODE_ACQUIRE);
    EXPECT(d3.target_slot == 0);
}

static void test_remove_slot_compacts_cleanly(void) {
    smoke_x_sched_t s;
    smoke_x_sched_init(&s);
    smoke_x_sched_add_slot(&s, 910000000U);
    smoke_x_sched_add_slot(&s, 915000000U);
    smoke_x_sched_add_slot(&s, 925000000U);
    EXPECT(s.count == 3);

    EXPECT(smoke_x_sched_remove_slot(&s, 1) == 0);
    EXPECT(s.count == 2);
    EXPECT(s.slots[0].frequency == 910000000U);
    EXPECT(s.slots[1].frequency == 925000000U);
}

int main(void) {
    RUN(test_single_unit_bg_sync_preserves_100pct_capture);
    RUN(test_offline_unit_still_visits_bg_sync_within_60s);
    RUN(test_two_units_phase_lock_with_drift);
    RUN(test_offline_second_unit_never_starves_active_unit);
    RUN(test_six_units_all_online);
    RUN(test_shared_frequency_units);
    RUN(test_add_unit_pairing_and_timeout);
    RUN(test_remove_slot_compacts_cleanly);

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
