#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_system.h>
#include "app_mqtt.h"
#include "app_watchdog.h"
#include "app_wifi.h"

#define CHECK_INTERVAL_MS 60000

static const char *TAG = "app_watchdog";

static void watchdog_task(void *arg) {
    (void)arg;
    const int limit_s = CONFIG_CONNECTIVITY_WATCHDOG_TIMEOUT_MIN * 60;
    int down_s = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(CHECK_INTERVAL_MS));
        /* Only judge connectivity when the device is meant to have it:
         * STA mode with MQTT enabled. Provisioning / deliberate AP mode
         * is out of scope (fallback recovery lives in app_wifi), and a
         * restart there would interrupt an active provisioning session. */
        if (app_mqtt_is_enabled() && !app_wifi_is_ap_mode() &&
            !app_mqtt_is_connected()) {
            down_s += CHECK_INTERVAL_MS / 1000;
            if (down_s >= limit_s) {
                ESP_LOGE(TAG,
                         "No MQTT broker connection for %d minutes despite "
                         "in-place recovery, restarting",
                         CONFIG_CONNECTIVITY_WATCHDOG_TIMEOUT_MIN);
                esp_restart();
            }
        } else {
            down_s = 0;
        }
    }
}

void app_watchdog_start(void) {
#if CONFIG_CONNECTIVITY_WATCHDOG_TIMEOUT_MIN == 0
    ESP_LOGI(TAG, "Connectivity watchdog disabled");
#else
    if (xTaskCreate(&watchdog_task, "app_watchdog", 3072, NULL, 5, NULL) !=
        pdPASS) {
        ESP_LOGE(TAG, "Failed to create watchdog task");
    }
#endif
}
