#ifndef SMOKE_X_TYPES_H
#define SMOKE_X_TYPES_H

/*
 * Plain data types shared between firmware controller (smoke_x.c), the
 * pure-C parser (smoke_x_parser.c), and the multi-unit scheduler
 * (smoke_x_sched.c). Kept ESP-IDF-free so parser and scheduler build
 * cleanly in host unit tests.
 */

#include <stdbool.h>
#include <stdint.h>

#define SMOKE_X_DEVICE_ID_LEN 8
#define SMOKE_X_DEVICE_NAME_LEN 24

#ifndef SMOKE_X_MAX_DEVICES
#define SMOKE_X_MAX_DEVICES 8
#endif

typedef struct {
    char device_id[SMOKE_X_DEVICE_ID_LEN]; /* null-terminated */
    unsigned int frequency;                /* Hz */
} smoke_x_sync_t;

/* Legacy single-device NVS layout (v1). Kept for automatic migration on boot. */
typedef struct {
    unsigned int frequency;
    char device_id[SMOKE_X_DEVICE_ID_LEN];
    unsigned int num_probes;
} smoke_x_config_t;

/* Per-unit configuration stored in the multi-unit NVS table (v2). */
typedef struct {
    uint32_t frequency;
    char device_id[SMOKE_X_DEVICE_ID_LEN];
    uint8_t num_probes; /* 2 or 4 */
    char name[SMOKE_X_DEVICE_NAME_LEN];
} smoke_x_device_config_t;

typedef struct {
    bool attached;
    double temp;
    bool alarm;
    union {
        int max_temp;
        int billows_target;
    };
    int min_temp;
} smoke_x_probe_t;

typedef struct {
    char device_id[SMOKE_X_DEVICE_ID_LEN]; /* null-terminated sender ID */
    unsigned int num_probes;
    const char *units;
    bool new_alarm;
    bool billows_attached;
    smoke_x_probe_t probes[4];
} smoke_x_state_t;

#endif
