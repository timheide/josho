/* Internal interface between wifi_manager.c and wifi_setup.c. */
#pragma once

#include "wifi_manager.h"
#include "esp_wifi.h"

/* Hotspot + STA interface without connecting (setup portal, scanning). */
esp_err_t wifi_mgr_setup_begin(void);

/* Try a network while the hotspot keeps running. On success the
 * credentials are saved and the connection is kept. */
esp_err_t wifi_mgr_setup_try(const char *ssid, const char *password,
                             wifi_mgr_error_t *err, esp_ip4_addr_t *ip);

/* Blocking scan; *n in: capacity, out: number of records. Sorted by RSSI. */
esp_err_t wifi_mgr_scan(wifi_ap_record_t *recs, uint16_t *n);
