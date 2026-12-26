#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include "cJSON.h"
#include "app_lora.h"
#include "smoke_x.h"
#include "smoke_x_parser.h"
#include "smoke_x_sched.h"

#define SMOKE_X_RF_MIN 902000000U
#define SMOKE_X_RF_MAX 928000000U
#define SMOKE_X_NVS_NAMESPACE "smoke_x"
#define SMOKE_X_NVS_LEGACY_CONFIG "config"
#define SMOKE_X_NVS_DEVICES_V2 "devices_v2"
#define SMOKE_X_NVS_V2_MAGIC 0x53585632U /* "SXV2" */

/* Compact ring buffer per unit: 360 samples = ~3 hours at 30 s cadence.
   360 * 4 * 2 bytes = 2.88 KB per unit (~23 KB total for 8 units). */
#define MAX_HISTORY_RECORDS 360
#define HISTORY_TEMP_DETACHED INT16_MIN

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t count;
    uint16_t reserved;
    smoke_x_device_config_t devices[SMOKE_X_MAX_DEVICES];
} smoke_x_nvs_v2_t;

typedef struct {
    smoke_x_device_config_t config;
    smoke_x_state_t state;
    bool has_data;
    int last_rssi;
    float last_snr;
    int16_t history[4][MAX_HISTORY_RECORDS];
    uint16_t hist_head;
    uint16_t hist_count;
} smoke_x_unit_t;

static const char *TAG = "smoke_x";
static const char *probe_names[4] = {SMOKE_X_PROBE_1, SMOKE_X_PROBE_2,
                                     SMOKE_X_PROBE_3, SMOKE_X_PROBE_4};

static SemaphoreHandle_t xSmokeXMutex = NULL;
static TaskHandle_t xSchedTask = NULL;
static smoke_x_unit_t units[SMOKE_X_MAX_DEVICES];
static size_t unit_count = 0;
static smoke_x_sched_t sched;
static char legacy_device_id[SMOKE_X_DEVICE_ID_LEN];

ESP_EVENT_DEFINE_BASE(SMOKE_X_EVENT);

static void wake_scheduler(void) {
    if (xSchedTask) {
        xTaskNotifyGive(xSchedTask);
    }
}

static bool valid_rf_freq(uint32_t freq) {
    return freq >= SMOKE_X_RF_MIN && freq <= SMOKE_X_RF_MAX;
}

static int find_unit_locked(const char *device_id) {
    if (!device_id || !device_id[0]) return -1;
    for (size_t i = 0; i < unit_count; i++) {
        if (strcmp(units[i].config.device_id, device_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void sync_legacy_id_locked(void) {
    if (unit_count > 0) {
        strlcpy(legacy_device_id, units[0].config.device_id,
                sizeof(legacy_device_id));
    } else {
        legacy_device_id[0] = '\0';
    }
}

static esp_err_t save_devices_to_nvram_locked(void) {
    smoke_x_nvs_v2_t blob = {0};
    blob.magic = SMOKE_X_NVS_V2_MAGIC;
    blob.version = 2;
    blob.count = (uint8_t)unit_count;
    for (size_t i = 0; i < unit_count; i++) {
        blob.devices[i] = units[i].config;
    }

    nvs_handle_t h_nvs;
    esp_err_t err = nvs_open(SMOKE_X_NVS_NAMESPACE, NVS_READWRITE, &h_nvs);
    if (err != ESP_OK) return err;

    err = nvs_set_blob(h_nvs, SMOKE_X_NVS_DEVICES_V2, &blob, sizeof(blob));
    if (err == ESP_OK) {
        /* Keep legacy v1 key synced to slot 0 so rolling back firmware never
           loses the primary unit. */
        smoke_x_config_t legacy = {0};
        if (unit_count > 0) {
            legacy.frequency = units[0].config.frequency;
            legacy.num_probes = units[0].config.num_probes;
            strlcpy(legacy.device_id, units[0].config.device_id,
                    sizeof(legacy.device_id));
        }
        (void)nvs_set_blob(h_nvs, SMOKE_X_NVS_LEGACY_CONFIG, &legacy,
                           sizeof(legacy));
        err = nvs_commit(h_nvs);
    }
    nvs_close(h_nvs);
    return err;
}

static esp_err_t load_devices_from_nvram_locked(void) {
    nvs_handle_t h_nvs;
    esp_err_t err = nvs_open(SMOKE_X_NVS_NAMESPACE, NVS_READWRITE, &h_nvs);
    if (err != ESP_OK) return err;

    /* 1. Try v2 multi-unit table first. */
    smoke_x_nvs_v2_t blob = {0};
    size_t len = sizeof(blob);
    err = nvs_get_blob(h_nvs, SMOKE_X_NVS_DEVICES_V2, &blob, &len);
    if (err == ESP_OK && len == sizeof(blob) &&
        blob.magic == SMOKE_X_NVS_V2_MAGIC && blob.version == 2 &&
        blob.count <= SMOKE_X_MAX_DEVICES) {
        unit_count = 0;
        smoke_x_sched_init(&sched);
        for (size_t i = 0; i < blob.count; i++) {
            const smoke_x_device_config_t *d = &blob.devices[i];
            if (valid_rf_freq(d->frequency) && d->device_id[0] != '\0' &&
                (d->num_probes == 2 || d->num_probes == 4)) {
                memset(&units[unit_count], 0, sizeof(units[unit_count]));
                units[unit_count].config = *d;
                units[unit_count].config.device_id[SMOKE_X_DEVICE_ID_LEN - 1] =
                    '\0';
                units[unit_count].config.name[SMOKE_X_DEVICE_NAME_LEN - 1] =
                    '\0';
                units[unit_count].state.num_probes = d->num_probes;
                units[unit_count].state.units = "°F";
                smoke_x_sched_add_slot(&sched, d->frequency);
                ESP_LOGI(TAG, "Loaded unit [%zu]: id=%s model=X%u freq=%" PRIu32
                              " Hz name='%s'",
                         unit_count, units[unit_count].config.device_id,
                         units[unit_count].config.num_probes,
                         units[unit_count].config.frequency,
                         units[unit_count].config.name);
                unit_count++;
            }
        }
        sync_legacy_id_locked();
        nvs_close(h_nvs);
        return ESP_OK;
    }

    /* 2. Migrate legacy v1 single-device config into slot 0 seamlessly. */
    smoke_x_config_t legacy = {0};
    len = sizeof(legacy);
    err = nvs_get_blob(h_nvs, SMOKE_X_NVS_LEGACY_CONFIG, &legacy, &len);
    nvs_close(h_nvs);

    unit_count = 0;
    smoke_x_sched_init(&sched);

    if (err == ESP_OK && len == sizeof(legacy) &&
        valid_rf_freq(legacy.frequency) && legacy.device_id[0] != '\0' &&
        (legacy.num_probes == 2 || legacy.num_probes == 4)) {
        memset(&units[0], 0, sizeof(units[0]));
        units[0].config.frequency = legacy.frequency;
        units[0].config.num_probes = (uint8_t)legacy.num_probes;
        strlcpy(units[0].config.device_id, legacy.device_id,
                sizeof(units[0].config.device_id));
        units[0].state.num_probes = legacy.num_probes;
        units[0].state.units = "°F";
        unit_count = 1;
        smoke_x_sched_add_slot(&sched, legacy.frequency);
        sync_legacy_id_locked();
        save_devices_to_nvram_locked();
        ESP_LOGI(TAG,
                 "Migrated legacy unit to slot 0: id=%s model=X%u freq=%" PRIu32
                 " Hz",
                 units[0].config.device_id, units[0].config.num_probes,
                 units[0].config.frequency);
        return ESP_OK;
    }

    sync_legacy_id_locked();
    ESP_LOGI(TAG, "No paired Smoke X units in NVS; starting pairing scan");
    return ESP_OK;
}

static void record_history_locked(smoke_x_unit_t *u) {
    uint16_t idx = u->hist_head;
    for (unsigned int i = 0; i < u->config.num_probes && i < 4; i++) {
        if (u->state.probes[i].attached) {
            long scaled = lround(u->state.probes[i].temp * 10.0);
            if (scaled <= HISTORY_TEMP_DETACHED) scaled = HISTORY_TEMP_DETACHED + 1;
            if (scaled > INT16_MAX) scaled = INT16_MAX;
            u->history[i][idx] = (int16_t)scaled;
        } else {
            u->history[i][idx] = HISTORY_TEMP_DETACHED;
        }
    }
    u->hist_head = (uint16_t)((u->hist_head + 1) % MAX_HISTORY_RECORDS);
    if (u->hist_count < MAX_HISTORY_RECORDS) {
        u->hist_count++;
    }
}

static void post_event(smoke_x_event_t id, int slot, const char *device_id) {
    smoke_x_event_data_t ev = {.slot = slot, .device_id = {0}};
    if (device_id) {
        strlcpy(ev.device_id, device_id, sizeof(ev.device_id));
    }
    esp_event_post(SMOKE_X_EVENT, id, &ev, sizeof(ev), pdMS_TO_TICKS(1000));
}

static void handle_sync_msg(const char *msg) {
    ESP_LOGI(TAG, "Received sync message: %s", msg);

    smoke_x_sync_t parsed = {0};
    if (smoke_x_parser_parse_sync(msg, &parsed) != 0) {
        ESP_LOGE(TAG, "Failed to parse sync message: %s", msg);
        return;
    }
    if (!valid_rf_freq(parsed.frequency)) {
        ESP_LOGE(TAG, "Sync frequency out of range: %u", parsed.frequency);
        return;
    }

    bool should_ack = false;
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (sched.pair_state != SMOKE_X_PAIR_WAIT_DATA) {
        int existing = find_unit_locked(parsed.device_id);
        if (existing < 0 && unit_count >= SMOKE_X_MAX_DEVICES) {
            ESP_LOGW(TAG, "Device table full (%d units); ignoring sync from %s",
                     SMOKE_X_MAX_DEVICES, parsed.device_id);
        } else {
            smoke_x_sched_on_sync(&sched, parsed.device_id, parsed.frequency,
                                  esp_timer_get_time());
            should_ack = true;
        }
    }
    xSemaphoreGive(xSmokeXMutex);

    if (!should_ack) {
        return;
    }

    char response[32];
    if (smoke_x_parser_format_success(parsed.device_id, response,
                                      sizeof(response)) < 0) {
        ESP_LOGE(TAG, "Failed to format sync acknowledgement");
        return;
    }

    /* Tune immediately to the unit's operating frequency and transmit ACK. */
    app_lora_set_frequency(parsed.frequency);
    app_lora_tx_msg_t tx_msg = {
        .msg = response,
        .repeat_interval_ms = 0,
        .sending_task = NULL,
    };
    ESP_LOGI(TAG, "Sending sync ACK on %u Hz: %s", parsed.frequency,
             tx_msg.msg);
    app_lora_start_tx(&tx_msg);
    wake_scheduler();
    post_event(SMOKE_X_EVENT_SYNC, -1, parsed.device_id);
}

static void handle_state_msg(const char *msg, unsigned int num_probes) {
    smoke_x_state_t parsed = {0};
    if (smoke_x_parser_parse_state(msg, num_probes, &parsed) != 0) {
        ESP_LOGE(TAG, "Failed to parse X%u state message: %s", num_probes, msg);
        return;
    }

    int rssi = 0;
    float snr = 0.0f;
    app_lora_get_last_rx_signal(&rssi, &snr);
    int64_t now_us = esp_timer_get_time();

    int matched_slot = -1;
    bool newly_paired = false;
    bool units_changed = false;

    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);

    /* Case A: Completing a pending pairing handshake. */
    if (sched.pair_state == SMOKE_X_PAIR_WAIT_DATA &&
        strcmp(parsed.device_id, sched.pair_pending_id) == 0) {
        int idx = find_unit_locked(parsed.device_id);
        if (idx >= 0) {
            units[idx].config.frequency = sched.pair_pending_freq;
            units[idx].config.num_probes = (uint8_t)num_probes;
            smoke_x_sched_update_slot(&sched, (size_t)idx,
                                      sched.pair_pending_freq);
            matched_slot = idx;
        } else if (unit_count < SMOKE_X_MAX_DEVICES) {
            idx = (int)unit_count++;
            memset(&units[idx], 0, sizeof(units[idx]));
            units[idx].config.frequency = sched.pair_pending_freq;
            units[idx].config.num_probes = (uint8_t)num_probes;
            strlcpy(units[idx].config.device_id, parsed.device_id,
                    sizeof(units[idx].config.device_id));
            smoke_x_sched_add_slot(&sched, sched.pair_pending_freq);
            matched_slot = idx;
        }
        if (matched_slot >= 0) {
            smoke_x_sched_finish_pairing(&sched);
            sync_legacy_id_locked();
            save_devices_to_nvram_locked();
            newly_paired = true;
            units_changed = true;
            ESP_LOGI(TAG,
                     "Paired unit [%d]: id=%s model=X%u freq=%" PRIu32 " Hz",
                     matched_slot, units[matched_slot].config.device_id,
                     units[matched_slot].config.num_probes,
                     units[matched_slot].config.frequency);
        }
    } else {
        /* Case B: Demux incoming packet strictly by device_id. */
        matched_slot = find_unit_locked(parsed.device_id);
    }

    if (matched_slot >= 0) {
        smoke_x_unit_t *u = &units[matched_slot];
        if (u->config.num_probes != num_probes) {
            u->config.num_probes = (uint8_t)num_probes;
            save_devices_to_nvram_locked();
            units_changed = true;
        }
        if (!u->has_data || u->state.units != parsed.units) {
            units_changed = true;
        }
        u->state = parsed;
        u->has_data = true;
        u->last_rssi = rssi;
        u->last_snr = snr;
        record_history_locked(u);
        smoke_x_sched_on_rx(&sched, (size_t)matched_slot, now_us);
    } else {
        ESP_LOGD(TAG, "Ignoring state packet from unpaired device_id=%s",
                 parsed.device_id);
    }

    xSemaphoreGive(xSmokeXMutex);

    if (matched_slot >= 0) {
        ESP_LOGI(TAG, "X%u DATA [slot %d id=%s]: %s", num_probes, matched_slot,
                 parsed.device_id, msg);
        wake_scheduler();
        if (newly_paired) {
            post_event(SMOKE_X_EVENT_SYNC_SUCCESS, matched_slot,
                       parsed.device_id);
        }
        if (units_changed) {
            post_event(SMOKE_X_EVENT_DISCOVERY_REQUIRED, matched_slot,
                       parsed.device_id);
        }
        post_event(SMOKE_X_EVENT_STATE_MSG_RECEIVED, matched_slot,
                   parsed.device_id);
    }
}

static void handle_rx(const char *msg) {
    switch (smoke_x_parser_count_commas(msg)) {
        case SMOKE_X_PARSER_NUM_COMMAS_SYNC:
            handle_sync_msg(msg);
            break;
        case SMOKE_X_PARSER_NUM_COMMAS_X2:
            handle_state_msg(msg, 2);
            break;
        case SMOKE_X_PARSER_NUM_COMMAS_X4:
            handle_state_msg(msg, 4);
            break;
        default:
            ESP_LOGE(TAG, "Received unrecognized message type: %s", msg);
            break;
    }
}

static void scheduler_task(void *pvParameter) {
    (void)pvParameter;
    ESP_LOGI(TAG, "Starting multi-unit LoRa scheduler task");
    while (1) {
        int64_t now_us = esp_timer_get_time();
        smoke_x_sched_decision_t dec;

        xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
        dec = smoke_x_sched_step(&sched, now_us);
        xSemaphoreGive(xSmokeXMutex);

        if (dec.pair_timed_out) {
            ESP_LOGI(TAG, "Add-unit pairing timed out; resuming scheduled RX");
        }
        if (dec.target_freq != 0) {
            app_lora_set_frequency(dec.target_freq);
        }

        uint32_t wait_ms = (uint32_t)(dec.wake_in_us / 1000LL);
        if (wait_ms < 50) wait_ms = 50;
        if (wait_ms > 5000) wait_ms = 5000;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

esp_err_t smoke_x_init() {
#if APP_DEBUG > 0
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif
    if (!xSmokeXMutex) {
        xSmokeXMutex = xSemaphoreCreateMutex();
    }

    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    esp_err_t err = load_devices_from_nvram_locked();
    if (err == ESP_OK && unit_count == 0) {
        smoke_x_sched_start_pairing(&sched, esp_timer_get_time());
    }
    uint32_t initial_freq =
        unit_count > 0 ? units[0].config.frequency : SMOKE_X_SCHED_X4_SYNC_FREQ;
    xSemaphoreGive(xSmokeXMutex);

    if (err == ESP_OK) {
        err = app_lora_init();
        if (err == ESP_OK) {
            app_lora_set_frequency(initial_freq);
        }
    }
    return err;
}

esp_err_t smoke_x_start() {
    app_lora_start_rx(handle_rx);
    if (!xSchedTask) {
        xTaskCreate(&scheduler_task, "smoke_x_sched", 4096, NULL, 5,
                    &xSchedTask);
    }
    return ESP_OK;
}

esp_err_t smoke_x_stop() {
    if (xSchedTask) {
        vTaskDelete(xSchedTask);
        xSchedTask = NULL;
    }
    app_lora_stop_rx();
    return ESP_OK;
}

bool smoke_x_is_configured() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    bool cfg = unit_count > 0;
    xSemaphoreGive(xSmokeXMutex);
    return cfg;
}

size_t smoke_x_get_device_count() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    size_t n = unit_count;
    xSemaphoreGive(xSmokeXMutex);
    return n;
}

int smoke_x_find_device_by_id(const char *device_id) {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    int idx = find_unit_locked(device_id);
    xSemaphoreGive(xSmokeXMutex);
    return idx;
}

esp_err_t smoke_x_get_device_info(size_t idx, smoke_x_device_info_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (idx >= unit_count) {
        xSemaphoreGive(xSmokeXMutex);
        return ESP_ERR_NOT_FOUND;
    }
    const smoke_x_unit_t *u = &units[idx];
    const smoke_x_sched_slot_t *sl = &sched.slots[idx];
    int64_t now_us = esp_timer_get_time();

    memset(out, 0, sizeof(*out));
    out->slot = idx;
    out->config = u->config;
    out->state = u->state;
    out->has_data = u->has_data;
    out->locked = sl->locked;
    out->last_rx_age_ms =
        sl->last_rx_us > 0 ? (now_us - sl->last_rx_us) / 1000LL : -1;
    out->period_ms = (uint32_t)(sl->period_us / 1000LL);
    out->last_rssi = u->last_rssi;
    out->last_snr = u->last_snr;
    xSemaphoreGive(xSmokeXMutex);
    return ESP_OK;
}

esp_err_t smoke_x_start_pairing() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (unit_count >= SMOKE_X_MAX_DEVICES) {
        xSemaphoreGive(xSmokeXMutex);
        return ESP_ERR_NO_MEM;
    }
    smoke_x_sched_start_pairing(&sched, esp_timer_get_time());
    xSemaphoreGive(xSmokeXMutex);
    wake_scheduler();
    ESP_LOGI(TAG, "Entered add-unit pairing scan (existing units preserved)");
    return ESP_OK;
}

esp_err_t smoke_x_cancel_pairing() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (unit_count > 0) {
        smoke_x_sched_finish_pairing(&sched);
    }
    xSemaphoreGive(xSmokeXMutex);
    wake_scheduler();
    return ESP_OK;
}

bool smoke_x_is_pairing() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    bool p = sched.pair_state != SMOKE_X_PAIR_IDLE;
    xSemaphoreGive(xSmokeXMutex);
    return p;
}

uint32_t smoke_x_get_active_frequency() {
    app_lora_params_t params;
    app_lora_get_params(&params);
    return params.frequency;
}

esp_err_t smoke_x_unpair_device(const char *device_id) {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (!device_id || !device_id[0]) {
        /* Legacy unpair-all */
        memset(units, 0, sizeof(units));
        unit_count = 0;
        smoke_x_sched_init(&sched);
        smoke_x_sched_start_pairing(&sched, esp_timer_get_time());
        sync_legacy_id_locked();
        save_devices_to_nvram_locked();
        xSemaphoreGive(xSmokeXMutex);
        wake_scheduler();
        ESP_LOGI(TAG, "Unpaired all Smoke X units");
        return ESP_OK;
    }

    int idx = find_unit_locked(device_id);
    if (idx < 0) {
        xSemaphoreGive(xSmokeXMutex);
        return ESP_ERR_NOT_FOUND;
    }
    for (size_t i = (size_t)idx + 1; i < unit_count; i++) {
        units[i - 1] = units[i];
    }
    unit_count--;
    memset(&units[unit_count], 0, sizeof(units[unit_count]));
    smoke_x_sched_remove_slot(&sched, (size_t)idx);
    if (unit_count == 0) {
        smoke_x_sched_start_pairing(&sched, esp_timer_get_time());
    }
    sync_legacy_id_locked();
    save_devices_to_nvram_locked();
    xSemaphoreGive(xSmokeXMutex);
    wake_scheduler();
    ESP_LOGI(TAG, "Unpaired Smoke X unit %s", device_id);
    return ESP_OK;
}

esp_err_t smoke_x_rename_device(const char *device_id, const char *name) {
    if (!device_id || !name) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    int idx = find_unit_locked(device_id);
    if (idx < 0) {
        xSemaphoreGive(xSmokeXMutex);
        return ESP_ERR_NOT_FOUND;
    }
    strlcpy(units[idx].config.name, name, sizeof(units[idx].config.name));
    save_devices_to_nvram_locked();
    xSemaphoreGive(xSmokeXMutex);
    post_event(SMOKE_X_EVENT_DISCOVERY_REQUIRED, idx, device_id);
    return ESP_OK;
}

esp_err_t smoke_x_sync() { return smoke_x_unpair_device(NULL); }

esp_err_t smoke_x_get_config(smoke_x_config_t *p_config) {
    if (!p_config) return ESP_ERR_INVALID_ARG;
    memset(p_config, 0, sizeof(*p_config));
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (unit_count > 0) {
        p_config->frequency = units[0].config.frequency;
        p_config->num_probes = units[0].config.num_probes;
        strlcpy(p_config->device_id, units[0].config.device_id,
                sizeof(p_config->device_id));
    }
    xSemaphoreGive(xSmokeXMutex);
    return ESP_OK;
}

esp_err_t smoke_x_get_state(smoke_x_state_t *p_state) {
    if (!p_state) return ESP_ERR_INVALID_ARG;
    memset(p_state, 0, sizeof(*p_state));
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (unit_count > 0) {
        *p_state = units[0].state;
    }
    xSemaphoreGive(xSmokeXMutex);
    return ESP_OK;
}

unsigned int smoke_x_get_num_records() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    unsigned int total = 0;
    for (size_t i = 0; i < unit_count; i++) {
        total += units[i].hist_count;
    }
    xSemaphoreGive(xSmokeXMutex);
    return total;
}

char *smoke_x_get_device_id() { return legacy_device_id; }

const char *smoke_x_get_units() {
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    const char *u = (unit_count > 0 && units[0].state.units)
                        ? units[0].state.units
                        : "°F";
    xSemaphoreGive(xSmokeXMutex);
    return u;
}

static void populate_unit_json_locked(cJSON *obj, size_t idx, int64_t now_us) {
    const smoke_x_unit_t *u = &units[idx];
    const smoke_x_sched_slot_t *sl = &sched.slots[idx];

    cJSON_AddStringToObject(obj, "deviceId", u->config.device_id);
    cJSON_AddStringToObject(obj, "deviceModel",
                            u->config.num_probes == 2 ? "X2" : "X4");
    cJSON_AddStringToObject(obj, "name", u->config.name);
    cJSON_AddNumberToObject(obj, "frequency", u->config.frequency);
    cJSON_AddBoolToObject(obj, "hasData", u->has_data);
    cJSON_AddBoolToObject(obj, "locked", sl->locked);
    cJSON_AddNumberToObject(
        obj, "lastRxAgeMs",
        sl->last_rx_us > 0 ? (double)((now_us - sl->last_rx_us) / 1000LL)
                           : -1.0);
    cJSON_AddNumberToObject(obj, "rssi", u->last_rssi);
    cJSON_AddNumberToObject(obj, "snr", u->last_snr);
    cJSON_AddStringToObject(obj, "units",
                            u->state.units ? u->state.units : "°F");
    cJSON_AddBoolToObject(obj, SMOKE_X_BILLOWS, u->state.billows_attached);

    if (!u->has_data) {
        return;
    }

    uint16_t start =
        (u->hist_count < MAX_HISTORY_RECORDS) ? 0 : u->hist_head;

    for (unsigned int i = 0; i < u->config.num_probes && i < 4; i++) {
        cJSON *p = cJSON_AddObjectToObject(obj, probe_names[i]);
        cJSON_AddBoolToObject(p, "attached", u->state.probes[i].attached);
        if (u->state.probes[i].attached) {
            cJSON_AddNumberToObject(p, SMOKE_X_CURRENT_TEMP,
                                    u->state.probes[i].temp);
        } else {
            cJSON_AddNullToObject(p, SMOKE_X_CURRENT_TEMP);
        }
        cJSON_AddNumberToObject(p, SMOKE_X_ALARM_MAX,
                                u->state.probes[i].max_temp);
        cJSON_AddNumberToObject(p, SMOKE_X_ALARM_MIN,
                                u->state.probes[i].min_temp);

        cJSON *hist = cJSON_AddArrayToObject(p, SMOKE_X_HISTORY);
        for (uint16_t k = 0; k < u->hist_count; k++) {
            uint16_t pos = (uint16_t)((start + k) % MAX_HISTORY_RECORDS);
            int16_t raw = u->history[i][pos];
            if (raw == HISTORY_TEMP_DETACHED) {
                cJSON_AddItemToArray(hist, cJSON_CreateNull());
            } else {
                cJSON_AddItemToArray(hist, cJSON_CreateNumber(raw / 10.0));
            }
        }
    }
}

char *smoke_x_get_data_json_alloc(const char *device_id) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);

    int primary = -1;
    if (device_id && device_id[0]) {
        primary = find_unit_locked(device_id);
    } else if (unit_count > 0) {
        primary = 0;
    }

    /* Populate legacy top-level probe_1..probe_4 keys for the primary/selected
       device so single-device clients continue working seamlessly. */
    if (primary >= 0) {
        populate_unit_json_locked(root, (size_t)primary, now_us);
    }

    cJSON *devices = cJSON_AddArrayToObject(root, "devices");
    for (size_t i = 0; i < unit_count; i++) {
        cJSON *entry = cJSON_CreateObject();
        populate_unit_json_locked(entry, i, now_us);
        cJSON_AddItemToArray(devices, entry);
    }

    xSemaphoreGive(xSmokeXMutex);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
