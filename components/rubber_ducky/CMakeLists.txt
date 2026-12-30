idf_component_register(
    SRCS "rubber_ducky.c"
    INCLUDE_DIRS "include"
    REQUIRES
        tft_display
        sd_card
        wifi_manager
        app_input
        fatfs
        wear_levelling
        esp_wifi
        esp_event
        esp_netif
        esp_http_server
        nvs_flash
        freertos
        espressif__esp_tinyusb
)
