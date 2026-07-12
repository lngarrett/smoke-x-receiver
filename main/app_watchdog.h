#pragma once

/* Last-resort connectivity watchdog: restarts the device if it has been
 * unable to reach the MQTT broker for a configured number of minutes
 * while in STA mode. All known wedge states are handled in place by
 * app_wifi / app_mqtt; this catches whatever isn't. */
void app_watchdog_start(void);
