#ifndef WIFI_REPEATER_H
#define WIFI_REPEATER_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the WiFi repeater.
 *
 * Connects to the network saved under "WiFi Setup" (wifi_manager) and
 * shares it through the stick's own hotspot (Josho-XXXX) with NAT. Draws
 * its own screen and serves a status page (http://192.168.4.1/).
 *
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND when no network is saved
 *         (the screen then tells the user to set one up)
 */
esp_err_t wifi_repeater_init(void);

/** @brief Stop the repeater and WiFi. */
void wifi_repeater_deinit(void);

bool wifi_repeater_is_running(void);

#ifdef __cplusplus
}
#endif

#endif // WIFI_REPEATER_H
