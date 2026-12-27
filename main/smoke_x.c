#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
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
#define RADIO_EVENT_RING_SIZE 32

typedef enum {
    SMOKE_X_RADIO_EV_TUNE = 0,
    SMOKE_X_RADIO_EV_RX_DATA,
    SMOKE_X_RADIO_EV_RX_SYNC,
    SMOKE_X_RADIO_EV_TX_ACK,
    SMOKE_X_RADIO_EV_RX_UNPAIRED,
    SMOKE_X_RADIO_EV_RX_UNKNOWN,
} smoke_x_radio_event_kind_t;

typedef struct {
    uint32_t seq;
    int64_t ts_ms;
    smoke_x_radio_event_kind_t kind;
    uint32_t frequency;
    uint32_t target_freq;
    int16_t rssi;
    int16_t snr_x10;
    uint16_t size;
    int8_t slot;
    bool is_new;
    char device_id[SMOKE_X_DEVICE_ID_LEN];
    char label[SMOKE_X_DEVICE_NAME_LEN];
    char detail[48];
} smoke_x_radio_event_t;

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
    uint32_t rx_count;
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

static smoke_x_radio_event_t radio_events[RADIO_EVENT_RING_SIZE];
static uint32_t radio_event_seq = 0;
static uint32_t radio_hop_count = 0;
static uint32_t radio_rx_count = 0;

ESP_EVENT_DEFINE_BASE(SMOKE_X_EVENT);

static const char *radio_event_kind_name(smoke_x_radio_event_kind_t kind) {
    switch (kind) {
        case SMOKE_X_RADIO_EV_TUNE:
            return "tune";
        case SMOKE_X_RADIO_EV_RX_DATA:
            return "rx_data";
        case SMOKE_X_RADIO_EV_RX_SYNC:
            return "rx_sync";
        case SMOKE_X_RADIO_EV_TX_ACK:
            return "tx_ack";
        case SMOKE_X_RADIO_EV_RX_UNPAIRED:
            return "rx_unpaired";
        default:
            return "rx_unknown";
    }
}

static void record_radio_event_locked(smoke_x_radio_event_kind_t kind,
                                      uint32_t frequency, uint32_t target_freq,
                                      int rssi, float snr, size_t size,
                                      int slot, bool is_new,
                                      const char *device_id, const char *label,
                                      const char *detail) {
    uint32_t seq = ++radio_event_seq;
    smoke_x_radio_event_t *ev = &radio_events[seq % RADIO_EVENT_RING_SIZE];
    memset(ev, 0, sizeof(*ev));
    ev->seq = seq;
    ev->ts_ms = esp_timer_get_time() / 1000LL;
    ev->kind = kind;
    ev->frequency = frequency;
    ev->target_freq = target_freq;
    ev->rssi = (int16_t)rssi;
    ev->snr_x10 = (int16_t)lroundf(snr * 10.0f);
    ev->size = (uint16_t)(size > 65535 ? 65535 : size);
    ev->slot = (int8_t)slot;
    ev->is_new = is_new;
    if (device_id) {
        strlcpy(ev->device_id, device_id, sizeof(ev->device_id));
    }
    if (label) {
        strlcpy(ev->label, label, sizeof(ev->label));
    }
    if (detail) {
        strlcpy(ev->detail, detail, sizeof(ev->detail));
    }
}

static void format_probes_summary(const smoke_x_state_t *st,
                                  unsigned int num_probes, char *out,
                                  size_t out_len) {
    out[0] = '\0';
    size_t pos = 0;
    unsigned int attached = 0;
    const char *unit_sym = (st->units && strstr(st->units, "C")) ? "C" : "F";
    for (unsigned int i = 0; i < num_probes && i < 4; i++) {
        if (!st->probes[i].attached) continue;
        int n = snprintf(out + pos, out_len - pos, "%s%.1f%s",
                         attached ? " / " : "", st->probes[i].temp,
                         attached == 0 ? unit_sym : "");
        if (n < 0 || (size_t)n >= out_len - pos) break;
        pos += (size_t)n;
        attached++;
    }
    if (attached == 0) {
        snprintf(out, out_len, "no probes");
    }
}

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

    int rssi = 0;
    float snr = 0.0f;
    app_lora_get_last_rx_signal(&rssi, &snr);
    uint32_t rx_freq = smoke_x_get_active_frequency();

    bool should_ack = false;
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    radio_rx_count++;
    record_radio_event_locked(SMOKE_X_RADIO_EV_RX_SYNC, rx_freq,
                              parsed.frequency, rssi, snr, strlen(msg), -1,
                              false, parsed.device_id, parsed.device_id,
                              "SYNC beacon");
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
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    record_radio_event_locked(SMOKE_X_RADIO_EV_TX_ACK, parsed.frequency, 0, 0,
                              0.0f, strlen(response), -1, false,
                              parsed.device_id, parsed.device_id, "SYNC ACK");
    xSemaphoreGive(xSmokeXMutex);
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

    uint32_t rx_freq = smoke_x_get_active_frequency();
    char summary[48];
    format_probes_summary(&parsed, num_probes, summary, sizeof(summary));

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
        u->rx_count++;
        radio_rx_count++;
        record_history_locked(u);
        smoke_x_sched_on_rx(&sched, (size_t)matched_slot, now_us);
        const char *lbl =
            u->config.name[0] ? u->config.name : u->config.device_id;
        record_radio_event_locked(SMOKE_X_RADIO_EV_RX_DATA, u->config.frequency,
                                  0, rssi, snr, strlen(msg), matched_slot,
                                  newly_paired, parsed.device_id, lbl, summary);
    } else {
        radio_rx_count++;
        record_radio_event_locked(SMOKE_X_RADIO_EV_RX_UNPAIRED, rx_freq, 0,
                                  rssi, snr, strlen(msg), -1, false,
                                  parsed.device_id, parsed.device_id, summary);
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
        default: {
            int rssi = 0;
            float snr = 0.0f;
            app_lora_get_last_rx_signal(&rssi, &snr);
            uint32_t rx_freq = smoke_x_get_active_frequency();
            size_t len = strlen(msg);
            char preview[32];
            size_t copy = len < sizeof(preview) - 1 ? len : sizeof(preview) - 1;
            for (size_t i = 0; i < copy; i++) {
                unsigned char c = (unsigned char)msg[i];
                preview[i] = (c >= 32 && c < 127) ? (char)c : '.';
            }
            preview[copy] = '\0';
            xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
            radio_rx_count++;
            record_radio_event_locked(SMOKE_X_RADIO_EV_RX_UNKNOWN, rx_freq, 0,
                                      rssi, snr, len, -1, false, "", "RAW",
                                      preview);
            xSemaphoreGive(xSmokeXMutex);
            ESP_LOGE(TAG, "Received unrecognized message type: %s", msg);
            break;
        }
    }
}

static void scheduler_task(void *pvParameter) {
    (void)pvParameter;
    ESP_LOGI(TAG, "Starting multi-unit LoRa scheduler task");
    uint32_t prev_freq = 0;
    smoke_x_sched_mode_t prev_mode = SMOKE_X_SCHED_MODE_IDLE;
    while (1) {
        int64_t now_us = esp_timer_get_time();
        smoke_x_sched_decision_t dec;

        xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
        dec = smoke_x_sched_step(&sched, now_us);
        if (dec.target_freq != 0 &&
            (dec.target_freq != prev_freq || dec.mode != prev_mode)) {
            if (dec.target_freq != prev_freq) {
                radio_hop_count++;
            }
            const char *lbl = "";
            const char *dev_id = "";
            if (dec.target_slot >= 0 && (size_t)dec.target_slot < unit_count) {
                dev_id = units[dec.target_slot].config.device_id;
                lbl = units[dec.target_slot].config.name[0]
                          ? units[dec.target_slot].config.name
                          : dev_id;
            }
            record_radio_event_locked(
                SMOKE_X_RADIO_EV_TUNE, dec.target_freq, 0, 0, 0.0f, 0,
                dec.target_slot, false, dev_id, lbl,
                smoke_x_sched_mode_name(dec.mode));
            prev_freq = dec.target_freq;
            prev_mode = dec.mode;
        }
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

typedef struct {
    smoke_x_json_write_fn write_fn;
    void *ctx;
    char buf[1024];
    size_t len;
    esp_err_t err;
} json_stream_t;

static void js_flush(json_stream_t *s) {
    if (s->err != ESP_OK || s->len == 0) return;
    s->err = s->write_fn(s->buf, s->len, s->ctx);
    s->len = 0;
}

static void js_raw(json_stream_t *s, const char *data, size_t n) {
    if (s->err != ESP_OK || n == 0) return;
    while (n > 0) {
        size_t avail = sizeof(s->buf) - s->len;
        if (avail == 0) {
            js_flush(s);
            if (s->err != ESP_OK) return;
            avail = sizeof(s->buf);
        }
        size_t take = n < avail ? n : avail;
        memcpy(s->buf + s->len, data, take);
        s->len += take;
        data += take;
        n -= take;
    }
}

static void js_puts(json_stream_t *s, const char *str) {
    js_raw(s, str, strlen(str));
}

static void js_printf(json_stream_t *s, const char *fmt, ...) {
    if (s->err != ESP_OK) return;
    char tmp[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1;
        js_raw(s, tmp, len);
    }
}

static void js_str(json_stream_t *s, const char *str) {
    js_raw(s, "\"", 1);
    if (str) {
        for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                char esc[2] = {'\\', (char)c};
                js_raw(s, esc, 2);
            } else if (c < 0x20) {
                js_printf(s, "\\u%04x", c);
            } else {
                js_raw(s, (const char *)p, 1);
            }
        }
    }
    js_raw(s, "\"", 1);
}

typedef struct {
    smoke_x_unit_t unit;
    bool locked;
    int64_t last_rx_age_ms;
} unit_data_snap_t;

static void stream_unit_fields(json_stream_t *s, const unit_data_snap_t *snap,
                               bool *first_field) {
    const smoke_x_unit_t *u = &snap->unit;
    if (!*first_field) js_raw(s, ",", 1);
    *first_field = false;

    js_puts(s, "\"deviceId\":");
    js_str(s, u->config.device_id);
    js_puts(s, ",\"deviceModel\":");
    js_str(s, u->config.num_probes == 2 ? "X2" : "X4");
    js_puts(s, ",\"name\":");
    js_str(s, u->config.name);
    js_printf(s, ",\"frequency\":%" PRIu32, u->config.frequency);
    js_printf(s, ",\"hasData\":%s", u->has_data ? "true" : "false");
    js_printf(s, ",\"locked\":%s", snap->locked ? "true" : "false");
    js_printf(s, ",\"lastRxAgeMs\":%" PRId64, snap->last_rx_age_ms);
    js_printf(s, ",\"rssi\":%d", u->last_rssi);
    js_printf(s, ",\"snr\":%.1f", (double)u->last_snr);
    js_puts(s, ",\"units\":");
    js_str(s, u->state.units ? u->state.units : "°F");
    js_printf(s, ",\"" SMOKE_X_BILLOWS "\":%s",
              u->state.billows_attached ? "true" : "false");

    if (!u->has_data) {
        return;
    }

    uint16_t start =
        (u->hist_count < MAX_HISTORY_RECORDS) ? 0 : u->hist_head;

    for (unsigned int i = 0; i < u->config.num_probes && i < 4; i++) {
        js_printf(s, ",\"%s\":{\"attached\":%s,\"" SMOKE_X_CURRENT_TEMP "\":",
                  probe_names[i], u->state.probes[i].attached ? "true" : "false");
        if (u->state.probes[i].attached) {
            js_printf(s, "%.1f", (double)u->state.probes[i].temp);
        } else {
            js_puts(s, "null");
        }
        js_printf(s, ",\"" SMOKE_X_ALARM_MAX "\":%.1f,\"" SMOKE_X_ALARM_MIN
                     "\":%.1f,\"" SMOKE_X_HISTORY "\":[",
                  (double)u->state.probes[i].max_temp,
                  (double)u->state.probes[i].min_temp);

        for (uint16_t k = 0; k < u->hist_count; k++) {
            uint16_t pos = (uint16_t)((start + k) % MAX_HISTORY_RECORDS);
            int16_t raw = u->history[i][pos];
            if (k > 0) js_raw(s, ",", 1);
            if (raw == HISTORY_TEMP_DETACHED) {
                js_puts(s, "null");
            } else {
                int whole = raw / 10;
                int frac = abs(raw % 10);
                if (raw < 0 && whole == 0) {
                    js_printf(s, "-0.%d", frac);
                } else {
                    js_printf(s, "%d.%d", whole, frac);
                }
            }
        }
        js_puts(s, "]}");
    }
}

static bool copy_unit_snap(size_t idx, int64_t now_us, unit_data_snap_t *out) {
    bool ok = false;
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    if (idx < unit_count) {
        out->unit = units[idx];
        out->locked = sched.slots[idx].locked;
        out->last_rx_age_ms =
            sched.slots[idx].last_rx_us > 0
                ? (now_us - sched.slots[idx].last_rx_us) / 1000LL
                : -1;
        ok = true;
    }
    xSemaphoreGive(xSmokeXMutex);
    return ok;
}

esp_err_t smoke_x_stream_data_json(const char *device_id,
                                   smoke_x_json_write_fn write_fn, void *ctx) {
    if (!write_fn) return ESP_ERR_INVALID_ARG;

    unit_data_snap_t *snap = malloc(sizeof(unit_data_snap_t));
    if (!snap) return ESP_ERR_NO_MEM;

    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);
    size_t count = unit_count;
    int primary = -1;
    if (device_id && device_id[0]) {
        primary = find_unit_locked(device_id);
    } else if (count > 0) {
        primary = 0;
    }
    xSemaphoreGive(xSmokeXMutex);

    json_stream_t s = {.write_fn = write_fn, .ctx = ctx, .len = 0, .err = ESP_OK};
    bool first_field = true;
    js_raw(&s, "{", 1);

    if (primary >= 0 && copy_unit_snap((size_t)primary, now_us, snap)) {
        stream_unit_fields(&s, snap, &first_field);
    }

    if (!first_field) js_raw(&s, ",", 1);
    js_puts(&s, "\"devices\":[");
    bool first_dev = true;
    for (size_t i = 0; i < count && s.err == ESP_OK; i++) {
        if (!copy_unit_snap(i, now_us, snap)) continue;
        if (!first_dev) js_raw(&s, ",", 1);
        first_dev = false;
        js_raw(&s, "{", 1);
        bool dev_first = true;
        stream_unit_fields(&s, snap, &dev_first);
        js_raw(&s, "}", 1);
    }
    js_puts(&s, "]}");
    js_flush(&s);

    free(snap);
    return s.err;
}

char *smoke_x_get_radio_debug_json_alloc(uint32_t since_seq) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    int64_t now_us = esp_timer_get_time();
    uint32_t active_freq = smoke_x_get_active_frequency();

    xSemaphoreTake(xSmokeXMutex, portMAX_DELAY);

    cJSON_AddNumberToObject(root, "nowMs", (double)(now_us / 1000LL));
    cJSON_AddNumberToObject(root, "seq", (double)radio_event_seq);
    cJSON_AddNumberToObject(root, "activeFrequency", (double)active_freq);
    cJSON_AddStringToObject(root, "mode", smoke_x_sched_mode_name(sched.mode));
    cJSON_AddNumberToObject(root, "modeSlot", (double)sched.target_slot);
    cJSON_AddNumberToObject(root, "hopCount", (double)radio_hop_count);
    cJSON_AddNumberToObject(root, "rxCount", (double)radio_rx_count);
    cJSON_AddBoolToObject(root, "isPairing",
                          sched.pair_state != SMOKE_X_PAIR_IDLE);
    cJSON_AddStringToObject(root, "pairPendingId", sched.pair_pending_id);
    cJSON_AddNumberToObject(root, "pairPendingFreq",
                            (double)sched.pair_pending_freq);
    cJSON_AddNumberToObject(root, "bandMin", (double)SMOKE_X_RF_MIN);
    cJSON_AddNumberToObject(root, "bandMax", (double)SMOKE_X_RF_MAX);
    cJSON_AddNumberToObject(root, "x4SyncFreq",
                            (double)SMOKE_X_SCHED_X4_SYNC_FREQ);
    cJSON_AddNumberToObject(root, "x2SyncFreq",
                            (double)SMOKE_X_SCHED_X2_SYNC_FREQ);
    cJSON_AddNumberToObject(root, "leadMs",
                            (double)(SMOKE_X_SCHED_LEAD_US / 1000LL));
    cJSON_AddNumberToObject(root, "tailMs",
                            (double)(SMOKE_X_SCHED_TAIL_US / 1000LL));

    cJSON *u_arr = cJSON_AddArrayToObject(root, "units");
    for (size_t i = 0; i < unit_count; i++) {
        const smoke_x_unit_t *u = &units[i];
        const smoke_x_sched_slot_t *sl = &sched.slots[i];
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "slot", (double)i);
        cJSON_AddStringToObject(entry, "deviceId", u->config.device_id);
        cJSON_AddStringToObject(entry, "name", u->config.name);
        cJSON_AddStringToObject(entry, "deviceModel",
                                u->config.num_probes == 2 ? "X2" : "X4");
        cJSON_AddNumberToObject(entry, "frequency", (double)u->config.frequency);
        cJSON_AddBoolToObject(entry, "locked", sl->locked);
        cJSON_AddBoolToObject(entry, "hasData", u->has_data);
        cJSON_AddNumberToObject(entry, "periodMs",
                                (double)(sl->period_us / 1000LL));
        cJSON_AddNumberToObject(
            entry, "lastRxAgeMs",
            sl->last_rx_us > 0 ? (double)((now_us - sl->last_rx_us) / 1000LL)
                               : -1.0);
        if (sl->locked && sl->next_rx_us > 0) {
            cJSON_AddNumberToObject(
                entry, "nextRxInMs",
                (double)((sl->next_rx_us - now_us) / 1000LL));
        } else {
            cJSON_AddNullToObject(entry, "nextRxInMs");
        }
        cJSON_AddNumberToObject(entry, "rssi", (double)u->last_rssi);
        cJSON_AddNumberToObject(entry, "snr", (double)u->last_snr);
        cJSON_AddNumberToObject(entry, "rxCount", (double)u->rx_count);
        cJSON_AddNumberToObject(entry, "misses", (double)sl->consecutive_misses);
        cJSON_AddItemToArray(u_arr, entry);
    }

    cJSON *ev_arr = cJSON_AddArrayToObject(root, "events");
    uint32_t latest = radio_event_seq;
    if (since_seq > latest) {
        /* Receiver rebooted since client's last poll; replay current ring. */
        since_seq = 0;
    }
    uint32_t start = (latest > RADIO_EVENT_RING_SIZE)
                         ? (latest - RADIO_EVENT_RING_SIZE + 1)
                         : 1;
    if (since_seq >= start) {
        start = since_seq + 1;
    }
    for (uint32_t s = start; s <= latest; s++) {
        const smoke_x_radio_event_t *ev =
            &radio_events[s % RADIO_EVENT_RING_SIZE];
        if (ev->seq != s) continue;
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "seq", (double)ev->seq);
        cJSON_AddNumberToObject(obj, "tsMs", (double)ev->ts_ms);
        cJSON_AddStringToObject(obj, "kind", radio_event_kind_name(ev->kind));
        cJSON_AddNumberToObject(obj, "freq", (double)ev->frequency);
        if (ev->target_freq) {
            cJSON_AddNumberToObject(obj, "targetFreq", (double)ev->target_freq);
        }
        if (ev->kind != SMOKE_X_RADIO_EV_TUNE &&
            ev->kind != SMOKE_X_RADIO_EV_TX_ACK) {
            cJSON_AddNumberToObject(obj, "rssi", (double)ev->rssi);
            cJSON_AddNumberToObject(obj, "snr", ev->snr_x10 / 10.0);
            cJSON_AddNumberToObject(obj, "size", (double)ev->size);
        }
        if (ev->slot >= 0) {
            cJSON_AddNumberToObject(obj, "slot", (double)ev->slot);
        }
        if (ev->is_new) {
            cJSON_AddBoolToObject(obj, "isNew", true);
        }
        if (ev->device_id[0]) {
            cJSON_AddStringToObject(obj, "deviceId", ev->device_id);
        }
        if (ev->label[0]) {
            cJSON_AddStringToObject(obj, "label", ev->label);
        }
        if (ev->detail[0]) {
            cJSON_AddStringToObject(obj, "detail", ev->detail);
        }
        cJSON_AddItemToArray(ev_arr, obj);
    }

    xSemaphoreGive(xSmokeXMutex);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
