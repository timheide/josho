#ifndef WIFI_USB_STICK_H
#define WIFI_USB_STICK_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the file manager: mounts the SD card, starts WiFi (saved
 *        network, otherwise the hotspot) and the web server, and draws the
 *        status screen. The page is at http://josho.local/files.
 *
 * @return ESP_OK, or the WiFi error (the screen then shows it)
 */
esp_err_t wifi_usb_stick_init(void);

/** @brief Stop the web server and WiFi and release the SD card. */
void wifi_usb_stick_deinit(void);

#ifdef __cplusplus
}
#endif

#endif // WIFI_USB_STICK_H
