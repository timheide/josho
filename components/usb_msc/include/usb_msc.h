#ifndef USB_MSC_H
#define USB_MSC_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

esp_err_t usb_msc_init(void);
void      usb_msc_deinit(void);
bool      usb_msc_is_running(void);

/* Capacity of the exposed SD card in MiB, or 0 if unknown/not running. */
uint64_t  usb_msc_card_size_mb(void);

#ifdef __cplusplus
}
#endif

#endif // USB_MSC_H
