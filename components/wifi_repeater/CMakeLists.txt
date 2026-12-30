idf_component_register(
    SRCS "wifi_repeater.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_netif esp_event esp_http_server
    PRIV_REQUIRES tft_display wifi_manager freertos lwip
)
