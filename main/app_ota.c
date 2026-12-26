#include "app_ota.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_spiffs.h>
#include <esp_system.h>
#include "cJSON.h"

#define OTA_CHUNK_SIZE 4096
#define ESP_IMAGE_HEADER_MAGIC 0xE9

static const char *TAG = "app_ota";

static void delayed_restart_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(600));
    ESP_LOGI(TAG, "Restarting after OTA update");
    esp_restart();
}

static void schedule_restart(void) {
    xTaskCreate(&delayed_restart_task, "ota_restart", 2048, NULL, 5, NULL);
}

void app_ota_confirm_running_app(void) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return;

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Confirmed OTA partition '%s' as valid",
                     running->label);
        } else {
            ESP_LOGW(TAG, "Failed to confirm OTA partition: %s",
                     esp_err_to_name(err));
        }
    }
}

esp_err_t app_ota_info_get_handler(httpd_req_t *req) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *spiffs = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "storage");
    const esp_app_desc_t *desc = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "otaSupported", next != NULL);
    cJSON_AddStringToObject(root, "runningPartition",
                            running ? running->label : "unknown");
    cJSON_AddStringToObject(root, "nextPartition", next ? next->label : "");
    cJSON_AddNumberToObject(root, "appSlotSize", next ? next->size : 0);
    cJSON_AddNumberToObject(root, "spiffsSize", spiffs ? spiffs->size : 0);
    cJSON_AddStringToObject(root, "version", desc ? desc->version : "");
    cJSON_AddStringToObject(root, "idfVersion", desc ? desc->idf_ver : "");
    cJSON_AddStringToObject(root, "compileDate", desc ? desc->date : "");
    cJSON_AddStringToObject(root, "compileTime", desc ? desc->time : "");
    cJSON_AddNumberToObject(root, "freeHeap", (double)xPortGetFreeHeapSize());

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

esp_err_t app_ota_app_post_handler(httpd_req_t *req) {
    const esp_partition_t *update_part =
        esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_send_err(
            req, HTTPD_500_INTERNAL_SERVER_ERROR,
            "No OTA partition available (flash OTA partition table via USB)");
        return ESP_FAIL;
    }
    if (req->content_len <= 0 ||
        (size_t)req->content_len > update_part->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Invalid firmware image size");
        return ESP_FAIL;
    }

    uint8_t *buf = malloc(OTA_CHUNK_SIZE);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    bool begun = false;
    int remaining = req->content_len;
    size_t total_written = 0;
    size_t next_log = 262144;
    int timeouts = 0;
    esp_err_t err = ESP_OK;

    ESP_LOGI(TAG, "Starting app OTA (%d bytes) -> partition '%s'",
             req->content_len, update_part->label);

    while (remaining > 0) {
        int to_read = remaining > OTA_CHUNK_SIZE ? OTA_CHUNK_SIZE : remaining;
        int n = httpd_req_recv(req, (char *)buf, to_read);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) {
                ESP_LOGE(TAG, "OTA recv timed out at %zu/%d bytes",
                         total_written, req->content_len);
                err = ESP_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0) {
            ESP_LOGE(TAG, "OTA recv failed (%d) at %zu/%d bytes", n,
                     total_written, req->content_len);
            err = ESP_FAIL;
            break;
        }
        if (!begun) {
            if (buf[0] != ESP_IMAGE_HEADER_MAGIC) {
                ESP_LOGE(TAG, "Invalid ESP image magic 0x%02x", buf[0]);
                err = ESP_ERR_OTA_VALIDATE_FAILED;
                break;
            }
            err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES,
                                &ota_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
                break;
            }
            begun = true;
        }
        err = esp_ota_write(ota_handle, buf, (size_t)n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            break;
        }
        total_written += (size_t)n;
        remaining -= n;
        if (total_written >= next_log) {
            ESP_LOGI(TAG, "OTA progress: %zu/%d bytes", total_written,
                     req->content_len);
            next_log += 262144;
        }
    }

    free(buf);

    if (err != ESP_OK) {
        if (begun) {
            esp_ota_abort(ota_handle);
        }
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            err == ESP_ERR_OTA_VALIDATE_FAILED
                                ? "Not a valid ESP32 firmware .bin"
                                : "OTA write failed");
        return ESP_FAIL;
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Firmware image validation failed");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s",
                 esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "Failed to set boot partition");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "App OTA complete (%zu bytes written to '%s')", total_written,
             update_part->label);
    char resp[160];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"partition\":\"%s\",\"bytes\":%zu,\"restarting\":true}",
             update_part->label, total_written);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    schedule_restart();
    return ESP_OK;
}

esp_err_t app_ota_spiffs_post_handler(httpd_req_t *req) {
    const esp_partition_t *spiffs = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "storage");
    if (!spiffs) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "SPIFFS storage partition not found");
        return ESP_FAIL;
    }
    if (req->content_len <= 0 || (size_t)req->content_len > spiffs->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Invalid storage.bin size");
        return ESP_FAIL;
    }

    uint8_t *buf = malloc(OTA_CHUNK_SIZE);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Starting SPIFFS OTA (%d bytes) -> '%s'", req->content_len,
             spiffs->label);
    esp_vfs_spiffs_unregister(NULL);

    esp_err_t err = ESP_OK;
    int remaining = req->content_len;
    size_t offset = 0;
    size_t erased_end = 0;
    int timeouts = 0;

    while (err == ESP_OK && remaining > 0) {
        int to_read = remaining > OTA_CHUNK_SIZE ? OTA_CHUNK_SIZE : remaining;
        int n = httpd_req_recv(req, (char *)buf, to_read);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) {
                err = ESP_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        timeouts = 0;
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        while (offset + (size_t)n > erased_end) {
            err = esp_partition_erase_range(spiffs, erased_end, 4096);
            if (err != ESP_OK) break;
            erased_end += 4096;
        }
        if (err == ESP_OK) {
            err = esp_partition_write(spiffs, offset, buf, (size_t)n);
            offset += (size_t)n;
            remaining -= n;
        }
    }

    free(buf);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS OTA failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "SPIFFS write failed");
        schedule_restart();
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "SPIFFS OTA complete (%zu bytes)", offset);
    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"partition\":\"storage\",\"bytes\":%zu,\"restarting\":true}",
             offset);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    schedule_restart();
    return ESP_OK;
}
