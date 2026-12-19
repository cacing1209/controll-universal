#pragma once

/*
 * Web config page (every interface: Ethernet, WiFi station and the setup AP):
 *   GET  /             status page, WiFi network picker, server URL, restart
 *   GET  /api/status   JSON status (eth_uplink_get_status) + firmware version from the app descriptor
 *   GET  /api/scan     JSON list of visible networks
 *   GET  /api/id       identity for network discovery, no login required
 *   POST /api/wifi     form fields ssid, password: saved to NVS, applied without reboot
 *   POST /api/url      form field url: saved to NVS, applied without reboot; empty = firmware default
 *   POST /api/restart  answers, then reboots the controller
 * The port is cfg->port (default 1080; port 80 is filtered by many ISP routers).
 * Requires eth_uplink_start() to have run.
 */

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* HTTP Basic auth, user "admin". NULL or "" = no login. Copied. */
    const char *password;
    int core_id;
    uint16_t port; /* 0 = 1080 */
} web_config_config_t;

esp_err_t web_config_start(const web_config_config_t *cfg);

#ifdef __cplusplus
}
#endif
