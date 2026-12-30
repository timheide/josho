idf_component_register(
    SRCS "wifi_manager.c" "wifi_setup.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_netif esp_event esp_http_server
    PRIV_REQUIRES nvs_flash mbedtls lwip tft_display bootloader_support espressif__mdns
)
