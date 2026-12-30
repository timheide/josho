idf_component_register(
    SRCS "usb_msc.c"
    INCLUDE_DIRS "include"
    REQUIRES
        sd_card
        espressif__esp_tinyusb
)
