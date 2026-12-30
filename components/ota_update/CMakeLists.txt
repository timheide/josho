idf_component_register(
    SRCS "ota_update.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES esp_https_ota esp_http_client app_update esp_app_format esp_partition
                  mbedtls tft_display wifi_manager app_input
)
