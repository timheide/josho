#ifndef SD_CARD_H
#define SD_CARD_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <dirent.h>
#include "esp_err.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sd_card_probe.h"

// SD Card SDMMC configuration for T-Dongle-S3
#define SD_MMC_CLK_PIN GPIO_NUM_12
#define SD_MMC_CMD_PIN GPIO_NUM_16
#define SD_MMC_D0_PIN GPIO_NUM_14
#define SD_MMC_D1_PIN GPIO_NUM_17
#define SD_MMC_D2_PIN GPIO_NUM_21
#define SD_MMC_D3_PIN GPIO_NUM_18

// SD Card mount point
#define SD_CARD_MOUNT_POINT "/sdcard"

/*
 * Card access in three steps. Every user that needs files calls
 * sd_card_init() (= open + probe + mount); users that need the raw card
 * (USB MSC) call sd_card_open() only.
 *
 *   sd_card_open()   SDMMC host and card ready, raw sectors usable, no FS
 *   sd_card_probe()  detect partition table (none/MBR/GPT) and the FS of
 *                    every volume (FAT12/16/32, exFAT, NTFS, ext)
 *   sd_card_mount()  open + probe, then mount the first volume with a
 *                    supported FS at SD_CARD_MOUNT_POINT
 *
 * sd_card_mount() returns ESP_ERR_NOT_SUPPORTED when the card only carries
 * file systems this firmware cannot mount and ESP_ERR_NOT_FOUND when it is
 * blank. sd_card_status_text() turns the result into a short display line.
 */
esp_err_t sd_card_open(void);
void      sd_card_close(void);                 // unmounts first if needed
esp_err_t sd_card_probe(sd_layout_t *out);     // out may be NULL
esp_err_t sd_card_mount(void);
void      sd_card_unmount(void);               // card stays open

esp_err_t sd_card_init(void);                  // mount; closes the card on failure
void sd_card_deinit(void);                     // unmount + close
bool sd_card_is_mounted(void);
sdmmc_card_t* sd_card_get_card_info(void);     // non-NULL while the card is open

const sd_layout_t *sd_card_get_layout(void);          // last probe result or NULL
const sd_volume_t *sd_card_get_mounted_volume(void);  // NULL if nothing mounted
bool sd_card_fs_supported(sd_fs_t fs);
const char *sd_card_status_text(char *buf, size_t len); // e.g. "FAT32 MBR", "exFAT unsupported"
bool sd_card_is_read_only(void);               // mounted, but writes are refused (e.g. dirty NTFS)
esp_err_t sd_card_get_space(uint64_t *total_bytes, uint64_t *free_bytes); // any file system

// File operations
FILE* sd_card_open_file(const char* path, const char* mode);
esp_err_t sd_card_close_file(FILE* file);
esp_err_t sd_card_delete_file(const char* path);
esp_err_t sd_card_create_directory(const char* path);
DIR* sd_card_open_directory(const char* path);
esp_err_t sd_card_close_directory(DIR* dir);
char* sd_card_list_files(const char* dir_path);

// File info
typedef struct {
    char name[256];
    bool is_directory;
    size_t size;
    time_t modified_time;
} sd_card_file_info_t;

esp_err_t sd_card_get_file_info(const char* path, sd_card_file_info_t* file_info);
esp_err_t sd_card_get_directory_contents(const char* dir_path, sd_card_file_info_t** files, int* file_count);

// Utility functions
char* sd_card_format_file_size(size_t size);
esp_err_t sd_card_get_free_space(size_t* free_bytes, size_t* total_bytes);

#endif // SD_CARD_H 