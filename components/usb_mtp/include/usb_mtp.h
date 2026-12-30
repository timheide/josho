#ifndef USB_MTP_H
#define USB_MTP_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exposes the SD card to the host as an MTP device (file level access).
 * Unlike MSC the card stays mounted on the ESP and the host cannot format it. */
esp_err_t usb_mtp_init(void);
void      usb_mtp_deinit(void);
bool      usb_mtp_is_running(void);

#ifdef __cplusplus
}
#endif

#endif // USB_MTP_H
