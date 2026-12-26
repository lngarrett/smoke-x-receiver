#ifndef APP_OTA_H
#define APP_OTA_H

#include <esp_err.h>
#include <esp_http_server.h>

/* Confirm the running OTA slot so bootloader rollback does not revert it. */
void app_ota_confirm_running_app(void);

/* HTTP handlers for Wi-Fi OTA updates and status. */
esp_err_t app_ota_info_get_handler(httpd_req_t *req);
esp_err_t app_ota_app_post_handler(httpd_req_t *req);
esp_err_t app_ota_spiffs_post_handler(httpd_req_t *req);

#endif
