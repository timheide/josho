idf_component_register(
    SRCS "main.c" "boot_anim.c"
    INCLUDE_DIRS "."
    REQUIRES "tft_display" "wifi_usb_stick" "wifi_repeater" "rubber_ducky" "usb_msc" "usb_mtp" "sd_card" "wifi_manager" "app_input" "ota_update"
    PRIV_REQUIRES "nvs_flash" "esp_system" "esp_driver_gpio" "freertos" "esp_timer" "esp_pm"
)
