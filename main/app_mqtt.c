#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_system.h>
#include <cJSON.h>
#include <mqtt_client.h>
#include <nvs.h>
#include "app_mqtt.h"
#include "smoke_x.h"
#include "smoke_x_parser.h"

#define NVS_NAMESPACE "mqtt_config"
#define MQTT_BUF_SIZE 1536

#define BOOL_TO_STR(b) ((b) ? "ON" : "OFF")

// Home Assistant specific things
// https://www.home-assistant.io/docs/mqtt/discovery/
#define HASS_MQTT_BASE_TOPIC "homeassistant"
#define HASS_MQTT_STATUS_TOPIC "homeassistant/status"
#define HASS_MQTT_HASS_BIRTH "online"
#define HASS_MQTT_STATE_TOPIC "homeassistant/smoke-x/state"
#define HASS_DEVICE "dev"
#define HASS_DEVICE_CLASS "dev_cla"
#define HASS_DEVICE_NAME "name"
#define HASS_EXPIRE_AFTER "exp_aft"
#define HASS_PAYLOAD_NOT_AVAIL "pl_not_avail"
#define HASS_STATE_TOPIC "stat_t"
#define HASS_UNIT_OF_MEASUREMENT "unit_of_meas"
#define HASS_VALUE_TEMPLATE "val_tpl"

static app_mqtt_params_t app_mqtt_params = {.uri = NULL,
                                            .identity = NULL,
                                            .username = NULL,
                                            .password = NULL,
                                            .ca_cert = NULL,
                                            .cert_auth = false,
                                            .client_cert = NULL,
                                            .client_key = NULL,
                                            .enabled = false,
                                            .ha_discovery = false,
                                            .ha_base_topic = NULL,
                                            .ha_status_topic = NULL,
                                            .ha_birth_payload = NULL,
                                            .state_topic = NULL};
static esp_mqtt_client_handle_t client = NULL;
static bool connected = false;
static const char *TAG = "app_mqtt";
static bool discovery_published[SMOKE_X_MAX_DEVICES];
/* Keep large publish buffers off the esp_event_loop_run_task (sys_evt) stack. */
static char mqtt_pub_buf[MQTT_BUF_SIZE];
static smoke_x_device_info_t mqtt_dev_info;

#define MQTT_PUBLISH(client, topic, buf)                                    \
    if (esp_mqtt_client_enqueue(client, topic, buf,                         \
                                strnlen(buf, MQTT_BUF_SIZE), 1, 0,          \
                                0) == ESP_FAIL) {                           \
        ESP_LOGE(TAG, "Failed to send message to server: %s", buf);         \
    }

static void reset_discovery_flags(void) {
    memset(discovery_published, 0, sizeof(discovery_published));
}

static void log_error_if_nonzero(const char *message, int error_code) {
    if (error_code != 0) {
        ESP_LOGE(TAG, "Last error %s: 0x%x", message, error_code);
    }
}

/* Build per-unit MQTT state topic.
 * Slot 0 preserves the exact configured state_topic (e.g.
 * "homeassistant/smoke-x/state") for zero-breakage compatibility with existing
 * Home Assistant entities and ClickHouse history.
 * Slots >= 1 publish to "<prefix>/<sanitized_device_id>/state". */
static void build_unit_state_topic(size_t slot, const char *device_id,
                                   char *out, size_t out_len) {
    const char *base = app_mqtt_params.state_topic
                           ? app_mqtt_params.state_topic
                           : HASS_MQTT_STATE_TOPIC;
    if (slot == 0) {
        strlcpy(out, base, out_len);
        return;
    }

    char prefix[96];
    strlcpy(prefix, base, sizeof(prefix));
    size_t plen = strlen(prefix);
    const char *suffix = "/state";
    size_t slen = strlen(suffix);
    if (plen > slen && strcmp(prefix + plen - slen, suffix) == 0) {
        prefix[plen - slen] = '\0';
    }

    char slug[32];
    if (smoke_x_parser_sanitize_id(device_id, slug, sizeof(slug)) < 0) {
        snprintf(slug, sizeof(slug), "unit_%zu", slot + 1);
    }
    snprintf(out, out_len, "%s/%s/state", prefix, slug);
}

static bool event_str_equals(const char *buf, int len, const char *expected) {
    if (!buf || !expected || len < 0) return false;
    return strlen(expected) == (size_t)len && strncmp(buf, expected, len) == 0;
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data) {
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRId32,
             base, event_id);
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_BEFORE_CONNECT:
            ESP_LOGI(TAG, "MQTT_EVENT_BEFORE_CONNECT");
            break;
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
            if (app_mqtt_params.ha_status_topic &&
                app_mqtt_params.ha_status_topic[0]) {
                esp_mqtt_client_subscribe(client,
                                          app_mqtt_params.ha_status_topic, 1);
            }
            reset_discovery_flags();
            connected = true;
            if (app_mqtt_params.ha_discovery) {
                smoke_x_event_data_t ev = {.slot = -1, .device_id = {0}};
                esp_event_post(SMOKE_X_EVENT, SMOKE_X_EVENT_DISCOVERY_REQUIRED,
                               &ev, sizeof(ev), pdMS_TO_TICKS(1000));
            }
            break;
        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED");
            break;
        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
            connected = false;
            break;
        case MQTT_EVENT_PUBLISHED:
            ESP_LOGD(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
            break;
        case MQTT_EVENT_DATA:
            if (event_str_equals(event->topic, event->topic_len,
                                 app_mqtt_params.ha_status_topic) &&
                event_str_equals(event->data, event->data_len,
                                 app_mqtt_params.ha_birth_payload)) {
                ESP_LOGI(TAG, "Home Assistant MQTT birth message received");
                reset_discovery_flags();
                if (app_mqtt_params.ha_discovery) {
                    smoke_x_event_data_t ev = {.slot = -1, .device_id = {0}};
                    esp_event_post(SMOKE_X_EVENT,
                                   SMOKE_X_EVENT_DISCOVERY_REQUIRED, &ev,
                                   sizeof(ev), pdMS_TO_TICKS(1000));
                }
            }
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
            if (event->error_handle->error_type ==
                MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                log_error_if_nonzero("reported from esp-tls",
                                     event->error_handle->esp_tls_last_esp_err);
                log_error_if_nonzero("reported from tls stack",
                                     event->error_handle->esp_tls_stack_err);
                log_error_if_nonzero(
                    "captured as transport's socket errno",
                    event->error_handle->esp_transport_sock_errno);
                ESP_LOGI(
                    TAG, "Last errno string (%s)",
                    strerror(event->error_handle->esp_transport_sock_errno));
            }
            break;
        default:
            ESP_LOGI(TAG, "Other event id:%d", event->event_id);
            break;
    }
}

static esp_err_t load_config_from_nvs() {
    esp_err_t err;
    nvs_handle_t h_nvs;
    size_t len = 0;

    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h_nvs);
    if (!err) {
        err = nvs_get_str(h_nvs, APP_MQTT_URI, NULL, &len);
        if (!err) {
            app_mqtt_params.uri = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_URI, app_mqtt_params.uri, &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_USERNAME, NULL, &len);
        if (!err) {
            app_mqtt_params.username = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_USERNAME,
                              app_mqtt_params.username, &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_PASSWORD, NULL, &len);
        if (!err) {
            app_mqtt_params.password = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_PASSWORD,
                              app_mqtt_params.password, &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_IDENTITY, NULL, &len);
        if (!err) {
            app_mqtt_params.identity = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_IDENTITY,
                              app_mqtt_params.identity, &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_CA_CERT, NULL, &len);
        if (!err) {
            app_mqtt_params.ca_cert = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_CA_CERT, app_mqtt_params.ca_cert,
                              &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_CLIENT_CERT, NULL, &len);
        if (!err) {
            app_mqtt_params.client_cert = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_CLIENT_CERT,
                              app_mqtt_params.client_cert, &len);
        }

        err = nvs_get_str(h_nvs, APP_MQTT_CLIENT_KEY, NULL, &len);
        if (!err) {
            app_mqtt_params.client_key = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_CLIENT_KEY,
                              app_mqtt_params.client_key, &len);
        }

        err = nvs_get_i8(h_nvs, APP_MQTT_CERT_AUTH,
                         (int8_t *)&app_mqtt_params.cert_auth);
        if (err) {
            app_mqtt_params.cert_auth = false;
        }

        err = nvs_get_i8(h_nvs, APP_MQTT_ENABLED,
                         (int8_t *)&app_mqtt_params.enabled);
        if (err) {
            app_mqtt_params.enabled = false;
        }

        err = nvs_get_i8(h_nvs, APP_MQTT_HA_DISCOVERY,
                         (int8_t *)&app_mqtt_params.ha_discovery);
        if (err) {
            app_mqtt_params.ha_discovery = false;
        }

        err = nvs_get_str(h_nvs, APP_MQTT_HA_BASE_TOPIC, NULL, &len);
        if (!err) {
            app_mqtt_params.ha_base_topic = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_HA_BASE_TOPIC,
                              app_mqtt_params.ha_base_topic, &len);
        } else {
            app_mqtt_params.ha_base_topic = HASS_MQTT_BASE_TOPIC;
        }

        err = nvs_get_str(h_nvs, APP_MQTT_HA_STATUS_TOPIC, NULL, &len);
        if (!err) {
            app_mqtt_params.ha_status_topic = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_HA_STATUS_TOPIC,
                              app_mqtt_params.ha_status_topic, &len);
        } else {
            app_mqtt_params.ha_status_topic = HASS_MQTT_STATUS_TOPIC;
        }

        err = nvs_get_str(h_nvs, APP_MQTT_HA_BIRTH_PAYLOAD, NULL, &len);
        if (!err) {
            app_mqtt_params.ha_birth_payload = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_HA_BIRTH_PAYLOAD,
                              app_mqtt_params.ha_birth_payload, &len);
        } else {
            app_mqtt_params.ha_birth_payload = HASS_MQTT_HASS_BIRTH;
        }

        err = nvs_get_str(h_nvs, APP_MQTT_STATE_TOPIC, NULL, &len);
        if (!err) {
            app_mqtt_params.state_topic = malloc(len);
            err = nvs_get_str(h_nvs, APP_MQTT_STATE_TOPIC,
                              app_mqtt_params.state_topic, &len);
        } else {
            app_mqtt_params.state_topic = HASS_MQTT_STATE_TOPIC;
        }

        nvs_close(h_nvs);
    }
    return err;
}

static esp_err_t save_config_to_nvs() {
    esp_err_t err;
    nvs_handle_t h_nvs;

    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h_nvs);
    if (!err) {
        err = nvs_set_str(h_nvs, APP_MQTT_URI, app_mqtt_params.uri);
        err = nvs_set_str(h_nvs, APP_MQTT_USERNAME, app_mqtt_params.username);
        err = nvs_set_str(h_nvs, APP_MQTT_PASSWORD, app_mqtt_params.password);
        err = nvs_set_str(h_nvs, APP_MQTT_IDENTITY, app_mqtt_params.identity);
        err = nvs_set_str(h_nvs, APP_MQTT_CA_CERT, app_mqtt_params.ca_cert);
        err = nvs_set_str(h_nvs, APP_MQTT_CLIENT_CERT,
                          app_mqtt_params.client_cert);
        err =
            nvs_set_str(h_nvs, APP_MQTT_CLIENT_KEY, app_mqtt_params.client_key);
        err = nvs_set_i8(h_nvs, APP_MQTT_CERT_AUTH,
                         (int8_t)app_mqtt_params.cert_auth);
        err = nvs_set_i8(h_nvs, APP_MQTT_ENABLED,
                         (int8_t)app_mqtt_params.enabled);
        err = nvs_set_i8(h_nvs, APP_MQTT_HA_DISCOVERY,
                         (int8_t)app_mqtt_params.ha_discovery);
        err = nvs_set_str(h_nvs, APP_MQTT_HA_BASE_TOPIC,
                          app_mqtt_params.ha_base_topic);
        err = nvs_set_str(h_nvs, APP_MQTT_HA_STATUS_TOPIC,
                          app_mqtt_params.ha_status_topic);
        err = nvs_set_str(h_nvs, APP_MQTT_HA_BIRTH_PAYLOAD,
                          app_mqtt_params.ha_birth_payload);
        err = nvs_set_str(h_nvs, APP_MQTT_STATE_TOPIC,
                          app_mqtt_params.state_topic);
        nvs_close(h_nvs);
    }
    return err;
}

static void update_client_status() {
    if (app_mqtt_params.enabled) {
        if (client) {
            app_mqtt_stop();
        }
        app_mqtt_start();
    } else {
        if (client) {
            app_mqtt_stop();
        }
    }
}

static esp_err_t init() {
    esp_err_t err;

    /* A previous client can still exist here: on Wi-Fi loss the stop path
     * is skipped when the broker connection had already dropped (connected
     * is false), and the next GOT_IP lands back in init(). Overwriting the
     * handle would leak a running client that fights this one for the
     * broker session (same client id) and its heap is never returned. */
    if (client) {
        esp_mqtt_client_destroy(client);
        client = NULL;
        connected = false;
    }

    err = load_config_from_nvs();

    if (!err && app_mqtt_params.enabled) {
        if (!app_mqtt_params.uri || strlen(app_mqtt_params.uri) < 1) {
            ESP_LOGE(TAG, "MQTT URI field is empty");
            err = 1;
        }

        if (!err) {
            esp_mqtt_client_config_t mqtt_cfg = {
                .broker.address.uri = app_mqtt_params.uri,
                .credentials.client_id = app_mqtt_params.identity,
                .credentials.username = app_mqtt_params.username,
                .credentials.authentication.password = app_mqtt_params.password,
            };

            if (strcasestr(app_mqtt_params.uri, "mqtts://")) {
                mqtt_cfg.broker.verification.certificate =
                    app_mqtt_params.ca_cert;
                if (app_mqtt_params.cert_auth && app_mqtt_params.client_cert &&
                    app_mqtt_params.client_key) {
                    mqtt_cfg.credentials.authentication.certificate =
                        app_mqtt_params.client_cert;
                    mqtt_cfg.credentials.authentication.key =
                        app_mqtt_params.client_key;
                }
            }

            client = esp_mqtt_client_init(&mqtt_cfg);
            err = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID,
                                                 mqtt_event_handler, NULL);
        }
    }
    return err;
}

esp_err_t app_mqtt_start() {
    esp_err_t err;

#if APP_DEBUG > 0
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif

    err = init();
    if (!err && app_mqtt_params.enabled) {
        ESP_LOGI(TAG, "Starting MQTT client");
        err = esp_mqtt_client_start(client);
    }

    return err;
}

bool app_mqtt_is_connected() { return connected; }

bool app_mqtt_is_enabled() { return app_mqtt_params.enabled; }

void app_mqtt_stop() {
    if (client) {
        ESP_LOGI(TAG, "Stopping MQTT client");
        esp_mqtt_client_destroy(client);
        connected = false;
        client = NULL;
    }
}

static void publish_discovery_slot(size_t slot) {
    if (!client || !connected || slot >= SMOKE_X_MAX_DEVICES) return;

    if (smoke_x_get_device_info(slot, &mqtt_dev_info) != ESP_OK) return;
    const smoke_x_device_info_t *info = &mqtt_dev_info;

    char *buf = mqtt_pub_buf;
    char topic_str[160];
    char state_topic[128];
    char slug[32];
    char id_prefix[48];
    char ha_dev_name[48];
    char entity_prefix[48];

    build_unit_state_topic(slot, info->config.device_id, state_topic,
                           sizeof(state_topic));
    if (smoke_x_parser_sanitize_id(info->config.device_id, slug, sizeof(slug)) <
        0) {
        snprintf(slug, sizeof(slug), "unit_%zu", slot + 1);
    }

    if (slot == 0) {
        /* Exact legacy naming so existing HA entities & ClickHouse history stay
           unbroken. */
        strlcpy(id_prefix, "smoke-x", sizeof(id_prefix));
        strlcpy(ha_dev_name, "Smoke X Receiver", sizeof(ha_dev_name));
        strlcpy(entity_prefix, "Smoke X", sizeof(entity_prefix));
    } else {
        snprintf(id_prefix, sizeof(id_prefix), "smoke-x_%s", slug);
        if (info->config.name[0]) {
            snprintf(ha_dev_name, sizeof(ha_dev_name), "Smoke X %.23s",
                     info->config.name);
        } else {
            snprintf(ha_dev_name, sizeof(ha_dev_name), "Smoke X %zu", slot + 1);
        }
        strlcpy(entity_prefix, "Smoke X", sizeof(entity_prefix));
    }

    const char *units = info->state.units ? info->state.units : "°F";

    ESP_LOGI(TAG, "Sending Home Assistant MQTT Discovery for slot %zu (%s)",
             slot, info->config.device_id);
    cJSON *root = cJSON_CreateObject();
    cJSON *device = cJSON_AddObjectToObject(root, HASS_DEVICE);
    cJSON_AddStringToObject(device, "name", ha_dev_name);
    cJSON_AddStringToObject(device, "identifiers", info->config.device_id);
    cJSON_AddStringToObject(device, "sw_version",
                            esp_app_get_description()->version);
    cJSON_AddStringToObject(device, "model",
                            info->config.num_probes == 2 ? "X2" : "X4");
    cJSON_AddStringToObject(device, "manufacturer", "ThermoWorks");
    cJSON_AddNumberToObject(root, HASS_EXPIRE_AFTER, 120);
    cJSON_AddStringToObject(root, HASS_PAYLOAD_NOT_AVAIL, "offline");
    cJSON_AddStringToObject(root, HASS_STATE_TOPIC, state_topic);

    char uniq_id[72];
    char entity_name[72];
    char tpl[64];

    snprintf(uniq_id, sizeof(uniq_id), "%s_billows_target", id_prefix);
    snprintf(entity_name, sizeof(entity_name), "%s Billows Target Temp",
             entity_prefix);
    cJSON_AddStringToObject(root, HASS_DEVICE_CLASS, "temperature");
    cJSON_AddStringToObject(root, HASS_UNIT_OF_MEASUREMENT, units);
    cJSON_AddStringToObject(root, "uniq_id", uniq_id);
    cJSON_AddStringToObject(root, HASS_DEVICE_NAME, entity_name);
    cJSON_AddStringToObject(root, HASS_VALUE_TEMPLATE,
                            "{{value_json.billows_target}}");
    cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
    snprintf(topic_str, sizeof(topic_str), "%s/sensor/%s/config",
             app_mqtt_params.ha_base_topic, uniq_id);
    MQTT_PUBLISH(client, topic_str, buf);
    cJSON_DeleteItemFromObject(root, HASS_DEVICE_CLASS);
    cJSON_DeleteItemFromObject(root, HASS_UNIT_OF_MEASUREMENT);

    for (unsigned int i = 0; i < info->config.num_probes; i++) {
        snprintf(uniq_id, sizeof(uniq_id), "%s_probe_%u_temp", id_prefix,
                 i + 1);
        snprintf(entity_name, sizeof(entity_name), "%s Probe %u Temp",
                 entity_prefix, i + 1);
        snprintf(tpl, sizeof(tpl), "{{value_json.probe_%u_temp}}", i + 1);
        cJSON_AddStringToObject(root, HASS_DEVICE_CLASS, "temperature");
        cJSON_AddStringToObject(root, HASS_UNIT_OF_MEASUREMENT, units);
        cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                                  cJSON_CreateString(entity_name));
        cJSON_ReplaceItemInObject(root, HASS_VALUE_TEMPLATE,
                                  cJSON_CreateString(tpl));
        cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
        snprintf(topic_str, sizeof(topic_str), "%s/sensor/%s/config",
                 app_mqtt_params.ha_base_topic, uniq_id);
        MQTT_PUBLISH(client, topic_str, buf);

        snprintf(uniq_id, sizeof(uniq_id), "%s_probe_%u_max", id_prefix, i + 1);
        snprintf(entity_name, sizeof(entity_name), "%s Probe %u Max",
                 entity_prefix, i + 1);
        snprintf(tpl, sizeof(tpl), "{{value_json.probe_%u_max}}", i + 1);
        cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                                  cJSON_CreateString(entity_name));
        cJSON_ReplaceItemInObject(root, HASS_VALUE_TEMPLATE,
                                  cJSON_CreateString(tpl));
        cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
        snprintf(topic_str, sizeof(topic_str), "%s/sensor/%s/config",
                 app_mqtt_params.ha_base_topic, uniq_id);
        MQTT_PUBLISH(client, topic_str, buf);

        snprintf(uniq_id, sizeof(uniq_id), "%s_probe_%u_min", id_prefix, i + 1);
        snprintf(entity_name, sizeof(entity_name), "%s Probe %u Min",
                 entity_prefix, i + 1);
        snprintf(tpl, sizeof(tpl), "{{value_json.probe_%u_min}}", i + 1);
        cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                                  cJSON_CreateString(entity_name));
        cJSON_ReplaceItemInObject(root, HASS_VALUE_TEMPLATE,
                                  cJSON_CreateString(tpl));
        cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
        snprintf(topic_str, sizeof(topic_str), "%s/sensor/%s/config",
                 app_mqtt_params.ha_base_topic, uniq_id);
        MQTT_PUBLISH(client, topic_str, buf);

        snprintf(uniq_id, sizeof(uniq_id), "%s_probe_%u_attached", id_prefix,
                 i + 1);
        snprintf(entity_name, sizeof(entity_name), "%s Probe %u Attached",
                 entity_prefix, i + 1);
        snprintf(tpl, sizeof(tpl), "{{value_json.probe_%u_attached}}", i + 1);
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_CLASS,
                                  cJSON_CreateString("plug"));
        cJSON_DeleteItemFromObject(root, HASS_UNIT_OF_MEASUREMENT);
        cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                                  cJSON_CreateString(entity_name));
        cJSON_ReplaceItemInObject(root, HASS_VALUE_TEMPLATE,
                                  cJSON_CreateString(tpl));
        cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
        snprintf(topic_str, sizeof(topic_str), "%s/binary_sensor/%s/config",
                 app_mqtt_params.ha_base_topic, uniq_id);
        MQTT_PUBLISH(client, topic_str, buf);

        snprintf(uniq_id, sizeof(uniq_id), "%s_probe_%u_alarm", id_prefix,
                 i + 1);
        snprintf(entity_name, sizeof(entity_name), "%s Probe %u Alarm",
                 entity_prefix, i + 1);
        snprintf(tpl, sizeof(tpl), "{{value_json.probe_%u_alarm}}", i + 1);
        cJSON_DeleteItemFromObject(root, HASS_DEVICE_CLASS);
        cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
        cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                                  cJSON_CreateString(entity_name));
        cJSON_ReplaceItemInObject(root, HASS_VALUE_TEMPLATE,
                                  cJSON_CreateString(tpl));
        cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
        snprintf(topic_str, sizeof(topic_str), "%s/binary_sensor/%s/config",
                 app_mqtt_params.ha_base_topic, uniq_id);
        MQTT_PUBLISH(client, topic_str, buf);
    }

    snprintf(uniq_id, sizeof(uniq_id), "%s_billows_attached", id_prefix);
    snprintf(entity_name, sizeof(entity_name), "%s Billows Attached",
             entity_prefix);
    cJSON_ReplaceItemInObject(root, "uniq_id", cJSON_CreateString(uniq_id));
    cJSON_ReplaceItemInObject(root, HASS_DEVICE_NAME,
                              cJSON_CreateString(entity_name));
    cJSON_AddStringToObject(root, HASS_DEVICE_CLASS, "plug");
    cJSON_ReplaceItemInObject(
        root, HASS_VALUE_TEMPLATE,
        cJSON_CreateString("{{value_json.billows_attached}}"));
    cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false);
    snprintf(topic_str, sizeof(topic_str), "%s/binary_sensor/%s/config",
             app_mqtt_params.ha_base_topic, uniq_id);
    MQTT_PUBLISH(client, topic_str, buf);

    cJSON_Delete(root);
    discovery_published[slot] = true;
}

void app_mqtt_publish_discovery_for(int slot) {
    if (!app_mqtt_params.ha_discovery || !connected) return;
    if (slot >= 0) {
        publish_discovery_slot((size_t)slot);
        return;
    }
    size_t count = smoke_x_get_device_count();
    for (size_t i = 0; i < count; i++) {
        publish_discovery_slot(i);
    }
}

void app_mqtt_publish_discovery() { app_mqtt_publish_discovery_for(-1); }

void app_mqtt_publish_state_for(int slot) {
    if (!client || !connected || slot < 0 || slot >= SMOKE_X_MAX_DEVICES) {
        return;
    }

    if (!discovery_published[slot] && app_mqtt_params.ha_discovery) {
        publish_discovery_slot((size_t)slot);
    }

    if (smoke_x_get_device_info((size_t)slot, &mqtt_dev_info) != ESP_OK ||
        !mqtt_dev_info.has_data) {
        return;
    }
    const smoke_x_device_info_t *info = &mqtt_dev_info;

    char *buf = mqtt_pub_buf;
    char state_topic[128];
    char tmp_str[32];

    build_unit_state_topic((size_t)slot, info->config.device_id, state_topic,
                           sizeof(state_topic));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device_id", info->config.device_id);
    cJSON_AddNumberToObject(root, "slot", (double)info->slot);
    cJSON_AddStringToObject(root, "model",
                            info->config.num_probes == 2 ? "X2" : "X4");
    cJSON_AddNumberToObject(root, "num_probes", info->config.num_probes);
    if (info->config.name[0]) {
        cJSON_AddStringToObject(root, "unit_name", info->config.name);
    }
    cJSON_AddNumberToObject(root, "frequency", info->config.frequency);
    cJSON_AddNumberToObject(root, "rssi", info->last_rssi);

    const smoke_x_state_t *st = &info->state;
    for (unsigned int i = 0; i < st->num_probes; i++) {
        snprintf(tmp_str, sizeof(tmp_str), "probe_%u_attached", i + 1);
        cJSON_AddStringToObject(root, tmp_str,
                                BOOL_TO_STR(st->probes[i].attached));
        if (st->probes[i].attached) {
            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_alarm", i + 1);
            cJSON_AddStringToObject(root, tmp_str,
                                    BOOL_TO_STR(st->probes[i].alarm));

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_temp", i + 1);
            cJSON_AddNumberToObject(root, tmp_str, st->probes[i].temp);

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_max", i + 1);
            cJSON_AddNumberToObject(root, tmp_str, st->probes[i].max_temp);

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_min", i + 1);
            cJSON_AddNumberToObject(root, tmp_str, st->probes[i].min_temp);

            if ((i == (st->num_probes - 1)) && st->billows_attached) {
                cJSON_AddNumberToObject(root, "billows_target",
                                        st->probes[i].billows_target);
                snprintf(tmp_str, sizeof(tmp_str), "probe_%u_max", i + 1);
                cJSON_ReplaceItemInObject(root, tmp_str,
                                          cJSON_CreateString("offline"));

                snprintf(tmp_str, sizeof(tmp_str), "probe_%u_min", i + 1);
                cJSON_ReplaceItemInObject(root, tmp_str,
                                          cJSON_CreateString("offline"));
            } else if (i == (st->num_probes - 1)) {
                cJSON_AddStringToObject(root, "billows_target", "offline");
            }
        } else {
            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_alarm", i + 1);
            cJSON_AddStringToObject(root, tmp_str, "offline");

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_temp", i + 1);
            cJSON_AddStringToObject(root, tmp_str, "offline");

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_max", i + 1);
            cJSON_AddStringToObject(root, tmp_str, "offline");

            snprintf(tmp_str, sizeof(tmp_str), "probe_%u_min", i + 1);
            cJSON_AddStringToObject(root, tmp_str, "offline");

            if (i == (st->num_probes - 1)) {
                cJSON_AddStringToObject(root, "billows_target", "offline");
            }
        }
    }
    cJSON_AddStringToObject(root, "billows_attached",
                            BOOL_TO_STR(st->billows_attached));
    if (cJSON_PrintPreallocated(root, buf, MQTT_BUF_SIZE, false)) {
        MQTT_PUBLISH(client, state_topic, buf);
    } else {
        ESP_LOGE(TAG, "MQTT state payload exceeded %d bytes", MQTT_BUF_SIZE);
    }

#if APP_DEBUG > 0
    ESP_LOGD(TAG, "Free Heap: %zu", xPortGetFreeHeapSize());
    ESP_LOGD(TAG, "Num Records: %u", smoke_x_get_num_records());
#endif

    cJSON_Delete(root);
}

void app_mqtt_publish_state() { app_mqtt_publish_state_for(0); }

void app_mqtt_get_params(app_mqtt_params_t *params) {
    memcpy(params, &app_mqtt_params, sizeof(app_mqtt_params_t));
}

esp_err_t app_mqtt_set_params(app_mqtt_params_t *params) {
    esp_err_t err;

    if (params->uri && params->username && params->password &&
        params->identity && params->ca_cert) {
        memcpy(&app_mqtt_params, params, sizeof(app_mqtt_params_t));
        err = save_config_to_nvs();
        update_client_status();
        return err;
    }
    return ESP_FAIL;
}
