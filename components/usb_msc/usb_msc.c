#include "usb_msc.h"
#include "sd_card.h"
#include "tinyusb.h"
#include "tinyusb_msc.h"
#include "esp_log.h"

static const char *TAG = "USB_MSC";

static bool s_running = false;
static tinyusb_msc_storage_handle_t s_storage_handle = NULL;

bool usb_msc_is_running(void) {
    return s_running;
}

uint64_t usb_msc_card_size_mb(void) {
    sdmmc_card_t *card = sd_card_get_card_info();
    if (!card) {
        return 0;
    }
    return ((uint64_t)card->csd.capacity) * card->csd.sector_size / (1024 * 1024);
}

esp_err_t usb_msc_init(void) {
    if (s_running) {
        ESP_LOGW(TAG, "Already running");
        return ESP_OK;
    }

    /* The host gets the raw card, so nothing may be mounted on the ESP side
     * (e.g. left over from WiFi Files). Only open the card. */
    if (sd_card_is_mounted()) {
        ESP_LOGI(TAG, "Unmounting SD card from VFS before handing it to the host");
        sd_card_unmount();
    }
    esp_err_t ret = sd_card_open();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card init failed: %s", esp_err_to_name(ret));
        return ESP_ERR_NOT_FOUND;   /* no card: the menu says so */
    }

    /* Informational: the host mounts whatever is on the card itself. */
    sd_card_probe(NULL);

    sdmmc_card_t *card = sd_card_get_card_info();
    if (!card) {
        ESP_LOGE(TAG, "No card info after init");
        sd_card_close();
        return ESP_ERR_NOT_FOUND;
    }

    /* Install TinyUSB with MSC task parameters */
    const tinyusb_config_t tusb_cfg = {
        .task = {
            .size     = 4096,
            .priority = 5,
            .xCoreID  = 0,
        },
    };
    ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB driver install failed: %s", esp_err_to_name(ret));
        sd_card_close();
        return ret;
    }

    /* Install MSC driver (no special flags needed) */
    const tinyusb_msc_driver_config_t msc_drv_cfg = {
        .callback     = NULL,
        .callback_arg = NULL,
    };
    ret = tinyusb_msc_install_driver(&msc_drv_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "MSC driver install failed: %s", esp_err_to_name(ret));
        tinyusb_driver_uninstall();
        sd_card_close();
        return ret;
    }

    /* Register the SD card as the MSC storage backend.
     * TINYUSB_MSC_STORAGE_MOUNT_USB = host gets access immediately. */
    const tinyusb_msc_storage_config_t msc_storage_cfg = {
        .medium = { .card = card },
        .fat_fs = {
            .base_path    = NULL,   /* use Kconfig default ("/data") — host owns it */
            .config = {
                .format_if_mount_failed = false,
                .max_files              = 5,
                .allocation_unit_size   = 16 * 1024,
            },
            .do_not_format = true,  /* never auto-format the user's card */
            .format_flags  = 0,
        },
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB,
    };
    ret = tinyusb_msc_new_storage_sdmmc(&msc_storage_cfg, &s_storage_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "MSC storage init failed: %s", esp_err_to_name(ret));
        tinyusb_msc_uninstall_driver();
        tinyusb_driver_uninstall();
        sd_card_close();
        return ret;
    }

    ESP_LOGI(TAG, "USB MSC ready — SD card exposed to host");
    s_running = true;
    return ESP_OK;
}

void usb_msc_deinit(void) {
    if (!s_running) return;

    if (s_storage_handle) {
        tinyusb_msc_delete_storage(s_storage_handle);
        s_storage_handle = NULL;
    }
    tinyusb_msc_uninstall_driver();
    tinyusb_driver_uninstall();
    sd_card_close();

    s_running = false;
    ESP_LOGI(TAG, "USB MSC stopped");
}
