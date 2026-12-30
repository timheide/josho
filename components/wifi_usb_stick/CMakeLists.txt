idf_component_register(
    SRCS "wifi_usb_stick.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES tft_display esp_http_server sd_card wifi_manager
    EMBED_TXTFILES "www/files.html"
)
