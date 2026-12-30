idf_component_register(
    SRCS "sd_card.c" "sd_card_probe.c" "sd_vfs.c" "sd_fs_ext4.c" "sd_fs_ntfs.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_sdmmc sdmmc fatfs
    PRIV_REQUIRES vfs lwext4 ntfs
) 