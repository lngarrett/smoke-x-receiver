#ifndef SMOKE_X_H
#define SMOKE_X_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_event.h>
#include "smoke_x_types.h"

#define SMOKE_X_PROBE_1 "probe_1"
#define SMOKE_X_PROBE_2 "probe_2"
#define SMOKE_X_PROBE_3 "probe_3"
#define SMOKE_X_PROBE_4 "probe_4"
#define SMOKE_X_BILLOWS "billows"
#define SMOKE_X_ALARM_MAX "alarm_max"
#define SMOKE_X_ALARM_MIN "alarm_min"
#define SMOKE_X_CURRENT_TEMP "current_temp"
#define SMOKE_X_HISTORY "history"

ESP_EVENT_DECLARE_BASE(SMOKE_X_EVENT);
typedef enum {
    SMOKE_X_EVENT_SYNC = 0,
    SMOKE_X_EVENT_SYNC_SUCCESS,
    SMOKE_X_EVENT_STATE_MSG_RECEIVED,
    SMOKE_X_EVENT_DISCOVERY_REQUIRED,
} smoke_x_event_t;

/* Event payload posted with SMOKE_X_EVENT_STATE_MSG_RECEIVED / DISCOVERY. */
typedef struct {
    int slot; /* 0..SMOKE_X_MAX_DEVICES-1, or -1 for all devices */
    char device_id[SMOKE_X_DEVICE_ID_LEN];
} smoke_x_event_data_t;

/* Snapshot of one paired unit for MQTT, Web UI, and OLED consumers. */
typedef struct {
    size_t slot;
    smoke_x_device_config_t config;
    smoke_x_state_t state;
    bool has_data;
    bool locked;
    int64_t last_rx_age_ms; /* -1 if never received */
    uint32_t period_ms;
    int last_rssi;
    float last_snr;
} smoke_x_device_info_t;

esp_err_t smoke_x_init();
bool smoke_x_is_configured();
esp_err_t smoke_x_sync(); /* legacy: unpairs all and enters pairing mode */
esp_err_t smoke_x_start();
esp_err_t smoke_x_stop();

/* Multi-unit operations */
size_t smoke_x_get_device_count();
esp_err_t smoke_x_get_device_info(size_t idx, smoke_x_device_info_t *out);
int smoke_x_find_device_by_id(const char *device_id);
esp_err_t smoke_x_start_pairing();
esp_err_t smoke_x_cancel_pairing();
bool smoke_x_is_pairing();
uint32_t smoke_x_get_active_frequency();
esp_err_t smoke_x_unpair_device(const char *device_id);
esp_err_t smoke_x_rename_device(const char *device_id, const char *name);

/* Heap-allocated JSON for /data (caller must free()). If device_id is NULL or
   empty, legacy top-level probe keys mirror slot 0 and a "devices" array lists
   all paired units. */
char *smoke_x_get_data_json_alloc(const char *device_id);

/* Heap-allocated JSON for /radio-debug (caller must free()). Returns live
   tuner state, unit schedule windows, and recent radio events with seq > since. */
char *smoke_x_get_radio_debug_json_alloc(uint32_t since_seq);

/* Legacy single-device helpers (operate on slot 0) */
esp_err_t smoke_x_get_config(smoke_x_config_t *p_config);
esp_err_t smoke_x_get_state(smoke_x_state_t *p_state);
unsigned int smoke_x_get_num_records();
const char *smoke_x_get_units();
char *smoke_x_get_device_id();

#endif
