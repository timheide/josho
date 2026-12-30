#include "sd_card.h"
#include "sd_fs_backend.h"
#include "esp_log.h"
#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "esp_heap_caps.h"
#include "diskio_impl.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>

static const char *TAG = "SD_Card";

/*
 * Card access is split in three layers:
 *   open   - SDMMC host + card initialised, raw sectors usable (MSC needs only this)
 *   probe  - partition table and file system of every volume detected
 *   mount  - the first volume with a supported file system is mounted at
 *            SD_CARD_MOUNT_POINT through a diskio driver that only sees that
 *            volume, so FAT works with or without MBR/GPT and on logical
 *            partitions alike.
 */

static sdmmc_card_t *card = NULL;
static bool sd_mounted = false;

static sd_layout_t s_layout;
static bool s_layout_valid = false;
static int s_vol = -1;              /* index into s_layout.vol of the mounted volume */
static esp_err_t s_last_err = ESP_OK;      /* why the last mount attempt failed */

static BYTE s_pdrv = FF_DRV_NOT_USED;
static uint32_t s_part_start;
static uint32_t s_part_sectors;

/* Non-FatFs file system currently mounted (NULL: FatFs or nothing). */
static const sd_fs_backend_t *s_backend;
static void *s_backend_vol;
static bool s_read_only;

static void sd_log_stack_watermark(const char *location) {
    (void)location; /* disabled for performance */
}

/* ------------------------------------------------------------------------ */
/* Card (raw)                                                                */
/* ------------------------------------------------------------------------ */

static void host_deinit(const sdmmc_host_t *host)
{
    if (host->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        host->deinit_p(host->slot);
    } else {
        host->deinit();
    }
}

esp_err_t sd_card_open(void) {
    if (card) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Initializing SD card via SDMMC...");

    // Add delay for power stabilization
    vTaskDelay(pdMS_TO_TICKS(100));

    // Configure SDMMC host
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED; // 40 MHz — doubles raw SD throughput vs default 20 MHz

    // Configure SDMMC slot for 4-bit mode on T-Dongle-S3
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 4;                        // 4-line mode (uses D0-D3)
    slot_config.clk = SD_MMC_CLK_PIN;             // CLK -> IO12
    slot_config.cmd = SD_MMC_CMD_PIN;             // CMD -> IO16
    slot_config.d0 = SD_MMC_D0_PIN;               // D0  -> IO14
    slot_config.d1 = SD_MMC_D1_PIN;               // D1  -> IO17
    slot_config.d2 = SD_MMC_D2_PIN;               // D2  -> IO21
    slot_config.d3 = SD_MMC_D3_PIN;               // D3  -> IO18
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;  // use internal pull-ups

    sdmmc_card_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= 3; attempt++) {
        ret = host.init();
        if (ret == ESP_OK) {
            ret = sdmmc_host_init_slot(host.slot, &slot_config);
            if (ret == ESP_OK) {
                ret = sdmmc_card_init(&host, c);
            }
            if (ret == ESP_OK) {
                break;
            }
            host_deinit(&host);
        }
        ESP_LOGW(TAG, "SD card init attempt %d failed: %s", attempt, esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card not available: %s", esp_err_to_name(ret));
        free(c);
        s_layout_valid = false;
        s_last_err = ret;
        return ret;
    }

    card = c;
    s_layout_valid = false;
    ESP_LOGI(TAG, "Card size: %llu MB", ((uint64_t) card->csd.capacity) * card->csd.sector_size / (1024 * 1024));
    return ESP_OK;
}

void sd_card_close(void) {
    sd_card_unmount();
    if (card) {
        host_deinit(&card->host);
        free(card);
        card = NULL;
        ESP_LOGI(TAG, "SD card released");
    }
    /* s_layout stays: it tells the UI why a mount failed. */
}

/* ------------------------------------------------------------------------ */
/* Probe                                                                     */
/* ------------------------------------------------------------------------ */

static int probe_read(void *ctx, uint32_t lba, uint8_t *buf)
{
    return sdmmc_read_sectors((sdmmc_card_t *)ctx, buf, lba, 1) == ESP_OK ? 0 : -1;
}

esp_err_t sd_card_probe(sd_layout_t *out) {
    if (!card) {
        return ESP_ERR_INVALID_STATE;
    }
    if (card->csd.sector_size != SD_SECTOR_SIZE) {
        ESP_LOGE(TAG, "Unsupported sector size %d", card->csd.sector_size);
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t *buf = heap_caps_malloc(SD_SECTOR_SIZE, MALLOC_CAP_DMA);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    int rc = sd_probe_layout(probe_read, card, (uint32_t)card->csd.capacity, buf, &s_layout);
    free(buf);
    if (rc != 0) {
        ESP_LOGE(TAG, "Reading the partition table failed");
        s_layout_valid = false;
        return ESP_FAIL;
    }
    s_layout_valid = true;

    ESP_LOGI(TAG, "Partition table: %s, %u volume(s)", sd_table_name(s_layout.table), s_layout.count);
    for (int i = 0; i < s_layout.count; i++) {
        const sd_volume_t *v = &s_layout.vol[i];
        ESP_LOGI(TAG, "  #%u type 0x%02x start %lu size %lu MB: %s", v->number, v->mbr_type,
                 (unsigned long)v->start, (unsigned long)(v->sectors / 2048), sd_fs_name(v->fs));
    }
    if (out) {
        *out = s_layout;
    }
    return ESP_OK;
}

const sd_layout_t *sd_card_get_layout(void) {
    return s_layout_valid ? &s_layout : NULL;
}

bool sd_card_fs_supported(sd_fs_t fs) {
    switch (fs) {
    case SD_FS_FAT12:
    case SD_FS_FAT16:
    case SD_FS_FAT32:
        return true;
    case SD_FS_EXFAT:
        return FF_FS_EXFAT != 0;
    case SD_FS_EXT:
    case SD_FS_NTFS:
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------------ */
/* Sector access to the selected volume (used by the non-FatFs backends)     */
/* ------------------------------------------------------------------------ */

int sd_card_vol_read(uint32_t lba, uint32_t count, void *buf)
{
    if (!card || (uint64_t)lba + count > s_part_sectors) {
        return -EINVAL;
    }
    esp_err_t err = sdmmc_read_sectors(card, buf, s_part_start + lba, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "read failed (0x%x)", err);
        return -EIO;
    }
    return 0;
}

int sd_card_vol_write(uint32_t lba, uint32_t count, const void *buf)
{
    if (!card || (uint64_t)lba + count > s_part_sectors) {
        return -EINVAL;
    }
    esp_err_t err = sdmmc_write_sectors(card, buf, s_part_start + lba, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write failed (0x%x)", err);
        return -EIO;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Volume block device for FatFs (one partition, sector 0 = its boot sector) */
/* ------------------------------------------------------------------------ */

static DSTATUS part_init(BYTE pdrv)
{
    (void)pdrv;
    return sdmmc_get_status(card) == ESP_OK ? 0 : STA_NOINIT;
}

static DSTATUS part_status(BYTE pdrv)
{
    (void)pdrv;
    return 0;
}

static DRESULT part_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
    (void)pdrv;
    if ((uint64_t)sector + count > s_part_sectors) {
        return RES_PARERR;
    }
    esp_err_t err = sdmmc_read_sectors(card, buff, s_part_start + sector, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "read failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

static DRESULT part_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
    (void)pdrv;
    if ((uint64_t)sector + count > s_part_sectors) {
        return RES_PARERR;
    }
    esp_err_t err = sdmmc_write_sectors(card, buff, s_part_start + sector, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

static DRESULT part_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *((DWORD *)buff) = s_part_sectors;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *((WORD *)buff) = card->csd.sector_size;
        return RES_OK;
#if FF_USE_TRIM
    case CTRL_TRIM: {
        const DWORD first = ((DWORD *)buff)[0];
        const DWORD last  = ((DWORD *)buff)[1];
        if (sdmmc_can_trim(card) != ESP_OK) {
            return RES_PARERR;
        }
        if (last < first || (uint64_t)last >= s_part_sectors) {
            return RES_PARERR;
        }
        sdmmc_erase_arg_t arg = sdmmc_can_discard(card) == ESP_OK ? SDMMC_DISCARD_ARG : SDMMC_ERASE_ARG;
        return sdmmc_erase_sectors(card, s_part_start + first, last - first + 1, arg) == ESP_OK ? RES_OK : RES_ERROR;
    }
#endif
    default:
        return RES_ERROR;
    }
}

static const ff_diskio_impl_t s_part_impl = {
    .init   = part_init,
    .status = part_status,
    .read   = part_read,
    .write  = part_write,
    .ioctl  = part_ioctl,
};

static const sd_fs_backend_t *backend_for(sd_fs_t fs)
{
    switch (fs) {
    case SD_FS_EXT:
        return &sd_fs_ext4;
    case SD_FS_NTFS:
        return &sd_fs_ntfs;
    default:
        return NULL; /* FAT12/16/32 and exFAT: FatFs */
    }
}

static esp_err_t mount_backend(const sd_fs_backend_t *be, const sd_volume_t *v)
{
    s_part_start = v->start;
    s_part_sectors = v->sectors;
    void *vol = NULL;
    int r = be->mount(v->sectors, false, &vol);
    if (r < 0) {
        ESP_LOGE(TAG, "%s mount failed (%d)", sd_fs_name(v->fs), r);
        return ESP_FAIL;
    }
    bool ro = be->is_read_only(vol);
    ESP_LOGD(TAG, "Backend mounted, registering VFS");
    r = sd_vfs_register(be, vol, ro);
    if (r < 0) {
        be->unmount(vol);
        return ESP_FAIL;
    }
    s_backend = be;
    s_backend_vol = vol;
    s_read_only = ro;
    return ESP_OK;
}

static esp_err_t mount_volume(const sd_volume_t *v)
{
    const sd_fs_backend_t *be = backend_for(v->fs);
    if (be) {
        return mount_backend(be, v);
    }

    BYTE pdrv;
    esp_err_t err = ff_diskio_get_drive(&pdrv);
    if (err != ESP_OK) {
        return err;
    }
    s_part_start = v->start;
    s_part_sectors = v->sectors;
    ff_diskio_register(pdrv, &s_part_impl);

    char drv[3] = {(char)('0' + pdrv), ':', 0};
    esp_vfs_fat_conf_t conf = {
        .base_path = SD_CARD_MOUNT_POINT,
        .fat_drive = drv,
        .max_files = 5,
    };
    FATFS *fs = NULL;
    err = esp_vfs_fat_register_cfg(&conf, &fs);
    if (err != ESP_OK) {
        ff_diskio_unregister(pdrv);
        return err;
    }
    FRESULT res = f_mount(fs, drv, 1);
    if (res != FR_OK) {
        ESP_LOGE(TAG, "f_mount failed (%d)", res);
        f_mount(NULL, drv, 0);
        esp_vfs_fat_unregister_path(SD_CARD_MOUNT_POINT);
        ff_diskio_unregister(pdrv);
        return ESP_FAIL;
    }
    s_pdrv = pdrv;
    s_read_only = false;
    return ESP_OK;
}

/* ------------------------------------------------------------------------ */
/* Mount                                                                     */
/* ------------------------------------------------------------------------ */

esp_err_t sd_card_mount(void) {
    if (sd_mounted) {
        return ESP_OK;
    }
    esp_err_t ret = sd_card_open();
    if (ret != ESP_OK) {
        return ret;
    }
    ret = sd_card_probe(NULL);
    if (ret != ESP_OK) {
        s_last_err = ret;
        return ret;
    }
    ESP_LOGD(TAG, "Probe done, mounting");

    /* First volume we can mount wins. */
    ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < s_layout.count; i++) {
        const sd_volume_t *v = &s_layout.vol[i];
        if (!sd_card_fs_supported(v->fs)) {
            if (v->fs != SD_FS_EMPTY && v->fs != SD_FS_UNKNOWN) {
                ret = ESP_ERR_NOT_SUPPORTED;
            }
            continue;
        }
        ret = mount_volume(v);
        if (ret == ESP_OK) {
            s_vol = i;
            sd_mounted = true;
            ESP_LOGI(TAG, "Mounted %s (%s #%u) at %s%s", sd_fs_name(v->fs),
                     sd_table_name(s_layout.table), v->number, SD_CARD_MOUNT_POINT,
                     s_read_only ? " read-only" : "");
            s_last_err = ESP_OK;
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Mounting volume #%u failed: %s", v->number, esp_err_to_name(ret));
    }

    if (ret == ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGE(TAG, "No volume with a supported file system");
    } else {
        ESP_LOGE(TAG, "No mountable volume found");
    }
    s_last_err = ret;
    return ret;
}

void sd_card_unmount(void) {
    if (!sd_mounted) {
        return;
    }
    if (s_backend) {
        sd_vfs_unregister();
        s_backend->unmount(s_backend_vol);
        s_backend = NULL;
        s_backend_vol = NULL;
    } else {
        char drv[3] = {(char)('0' + s_pdrv), ':', 0};
        f_mount(NULL, drv, 0);
        esp_vfs_fat_unregister_path(SD_CARD_MOUNT_POINT);
        ff_diskio_unregister(s_pdrv);
        s_pdrv = FF_DRV_NOT_USED;
    }
    s_read_only = false;
    s_vol = -1;
    sd_mounted = false;
    ESP_LOGI(TAG, "SD card unmounted");
}

// Initialize SD card: open, detect layout and mount the file system
esp_err_t sd_card_init(void) {
    esp_err_t ret = sd_card_mount();
    if (ret != ESP_OK) {
        sd_card_close();
    }
    return ret;
}

// Deinitialize SD card
void sd_card_deinit(void) {
    sd_card_close();
}

// Check if SD card is mounted
bool sd_card_is_mounted(void) {
    return sd_mounted;
}

// Get card info
sdmmc_card_t* sd_card_get_card_info(void) {
    return card;
}

bool sd_card_is_read_only(void) {
    return sd_mounted && s_read_only;
}

esp_err_t sd_card_get_space(uint64_t *total_bytes, uint64_t *free_bytes) {
    if (!sd_mounted || !total_bytes || !free_bytes) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_backend) {
        return s_backend->statfs(s_backend_vol, total_bytes, free_bytes) == 0 ? ESP_OK : ESP_FAIL;
    }
    return esp_vfs_fat_info(SD_CARD_MOUNT_POINT, total_bytes, free_bytes);
}

const sd_volume_t *sd_card_get_mounted_volume(void) {
    return (sd_mounted && s_vol >= 0) ? &s_layout.vol[s_vol] : NULL;
}

const char *sd_card_status_text(char *buf, size_t len) {
    const sd_volume_t *v = sd_card_get_mounted_volume();
    if (v) {
        snprintf(buf, len, "%s %s%s", sd_fs_name(v->fs), sd_table_name(s_layout.table),
                 s_read_only ? " RO" : "");
        return buf;
    }
    if (!s_layout_valid) {
        snprintf(buf, len, "%s", s_last_err == ESP_OK ? "not mounted" : "no card");
        return buf;
    }
    /* Probed but nothing mounted: name what is on the card. */
    for (int i = 0; i < s_layout.count; i++) {
        sd_fs_t fs = s_layout.vol[i].fs;
        if (fs != SD_FS_EMPTY && fs != SD_FS_UNKNOWN) {
            snprintf(buf, len, "%s %s", sd_fs_name(fs),
                     sd_card_fs_supported(fs) ? "mount failed" : "unsupported");
            return buf;
        }
    }
    snprintf(buf, len, "%s", s_layout.count ? "unformatted" : "no partition");
    return buf;
}

// Open file
FILE* sd_card_open_file(const char* path, const char* mode) {
    if (!sd_mounted) {
        ESP_LOGE(TAG, "SD card not mounted");
        return NULL;
    }
    
    char full_path[1024]; // Increased buffer size to prevent truncation
    if (snprintf(full_path, sizeof(full_path), "%s%s", SD_CARD_MOUNT_POINT, path) >= sizeof(full_path)) {
        ESP_LOGE(TAG, "Path too long: %s", path);
        return NULL;
    }
    
    ESP_LOGI(TAG, "Opening file: '%s' with mode '%s' (input path: '%s')", full_path, mode, path);
    FILE* f = fopen(full_path, mode);
    if (!f) {
        ESP_LOGE(TAG, "fopen failed: '%s', mode '%s', errno=%d (%s)", full_path, mode, errno, strerror(errno));
    } else {
        ESP_LOGI(TAG, "File opened successfully: %s", full_path);
    }
    return f;
}

// Close file
esp_err_t sd_card_close_file(FILE* file) {
    if (file == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    fclose(file);
    return ESP_OK;
}

// Delete file
esp_err_t sd_card_delete_file(const char* path) {
    if (!sd_mounted) {
        ESP_LOGE(TAG, "SD card not mounted");
        return ESP_ERR_INVALID_STATE;
    }
    
    char full_path[1024]; // Increased buffer size to prevent truncation
    if (snprintf(full_path, sizeof(full_path), "%s%s", SD_CARD_MOUNT_POINT, path) >= sizeof(full_path)) {
        ESP_LOGE(TAG, "Path too long: %s", path);
        return ESP_ERR_INVALID_ARG;
    }
    
    if (remove(full_path) == 0) {
        ESP_LOGI(TAG, "File deleted: %s", path);
        return ESP_OK;
    } else {
        ESP_LOGE(TAG, "Failed to delete file: %s", path);
        return ESP_FAIL;
    }
}

// Create directory
esp_err_t sd_card_create_directory(const char* path) {
    if (!sd_mounted) {
        ESP_LOGE(TAG, "SD card not mounted");
        return ESP_ERR_INVALID_STATE;
    }
    
    char full_path[1024]; // Increased buffer size to prevent truncation
    if (snprintf(full_path, sizeof(full_path), "%s%s", SD_CARD_MOUNT_POINT, path) >= sizeof(full_path)) {
        ESP_LOGE(TAG, "Path too long: %s", path);
        return ESP_ERR_INVALID_ARG;
    }
    
    if (mkdir(full_path, 0755) == 0) {
        ESP_LOGI(TAG, "Directory created: %s", path);
        return ESP_OK;
    } else {
        ESP_LOGE(TAG, "Failed to create directory: %s", path);
        return ESP_FAIL;
    }
}

// Open directory
DIR* sd_card_open_directory(const char* path) {
    if (!sd_mounted) {
        ESP_LOGE(TAG, "SD card not mounted");
        return NULL;
    }
    
    char full_path[1024]; // Increased buffer size to prevent truncation
    if (snprintf(full_path, sizeof(full_path), "%s%s", SD_CARD_MOUNT_POINT, path) >= sizeof(full_path)) {
        ESP_LOGE(TAG, "Path too long: %s", path);
        return NULL;
    }
    
    return opendir(full_path);
}

// Close directory
esp_err_t sd_card_close_directory(DIR* dir) {
    if (dir == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    closedir(dir);
    return ESP_OK;
}

// List files in directory (HTML format)
char* sd_card_list_files(const char* dir_path) {
    const char* safe_dir_path = (dir_path && dir_path[0]) ? dir_path : "/";
    sd_log_stack_watermark("list_files_start");
    ESP_LOGI(TAG, "Listing directory: %s", safe_dir_path);
    size_t full_path_len = strlen(SD_CARD_MOUNT_POINT) + strlen(safe_dir_path) + 1;
    char* full_path = malloc(full_path_len);
    if (!full_path) {
        return strdup("<ul class=\"files\"><li>Memory allocation failed</li></ul>");
    }
    snprintf(full_path, full_path_len, "%s%s", SD_CARD_MOUNT_POINT, safe_dir_path);

    DIR* dir = opendir(full_path);
    if (!dir) {
        ESP_LOGE(TAG, "Failed to open directory: %s", full_path);
        free(full_path);
        return strdup("<ul class=\"files\"><li>Failed to open directory</li></ul>");
    }

    size_t output_capacity = 8192;
    char* output_buffer = malloc(output_capacity);
    if (!output_buffer) {
        closedir(dir);
        free(full_path);
        return strdup("<ul class=\"files\"><li>Memory allocation failed</li></ul>");
    }
    output_buffer[0] = '\0';
    size_t output_pos = 0;

    int written = snprintf(output_buffer + output_pos, output_capacity - output_pos, "<ul class=\"files\">");
    if (written < 0 || (size_t)written >= output_capacity - output_pos) {
        closedir(dir);
        free(full_path);
        free(output_buffer);
        return strdup("<ul class=\"files\"><li>Buffer error</li></ul>");
    }
    output_pos += (size_t)written;

    // Add parent directory link if not at root.
    if (strcmp(safe_dir_path, "/") != 0) {
        char* parent_dir = strdup(safe_dir_path);
        if (parent_dir) {
            char* last_slash = strrchr(parent_dir, '/');
            if (last_slash && last_slash != parent_dir) {
                *last_slash = '\0';
            } else {
                parent_dir[0] = '/';
                parent_dir[1] = '\0';
            }
            written = snprintf(output_buffer + output_pos, output_capacity - output_pos,
                               "<li class=\"directory\"><a href=\"?dir=%s\">..</a> (Parent Directory)</li>",
                               parent_dir);
            free(parent_dir);
            if (written > 0 && (size_t)written < output_capacity - output_pos) {
                output_pos += (size_t)written;
            }
        }
    }

    /* Heap-allocate the per-entry line buffer to keep the httpd task stack lean */
    const size_t LINE_SIZE = 1536;
    char* line = malloc(LINE_SIZE);
    if (!line) {
        closedir(dir);
        free(full_path);
        free(output_buffer);
        return strdup("<ul class=\"files\"><li>Memory allocation failed</li></ul>");
    }

    struct dirent* entry;
    char file_size[32];

    size_t listed_count = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }

        /* Build relative path: avoid double slash when at root ("/") */
        bool at_root = (strcmp(safe_dir_path, "/") == 0);
        size_t rel_path_len = strlen(safe_dir_path) + 1 + strlen(entry->d_name) + 1;
        char* file_path = malloc(rel_path_len);
        if (!file_path) {
            continue;
        }
        if (at_root) {
            snprintf(file_path, rel_path_len, "/%s", entry->d_name);
        } else {
            snprintf(file_path, rel_path_len, "%s/%s", safe_dir_path, entry->d_name);
        }

        size_t abs_path_len = strlen(SD_CARD_MOUNT_POINT) + strlen(file_path) + 1;
        char* full_file_path = malloc(abs_path_len);
        if (!full_file_path) {
            free(file_path);
            continue;
        }
        snprintf(full_file_path, abs_path_len, "%s%s", SD_CARD_MOUNT_POINT, file_path);

        if (entry->d_type == DT_DIR) {
            written = snprintf(line, LINE_SIZE,
                               "<li class=\"directory\"><a href=\"?dir=%s\">%s</a></li>",
                               file_path, entry->d_name);
            if (written > 0 && (size_t)written < LINE_SIZE) {
                size_t line_len = (size_t)written;
                if (output_pos + line_len < output_capacity) {
                    memcpy(output_buffer + output_pos, line, line_len + 1);
                    output_pos += line_len;
                } else {
                    ESP_LOGW(TAG, "Output buffer full, truncating directory list");
                    free(full_file_path);
                    free(file_path);
                    break;
                }
            }
        } else {
            struct stat st;
            if (stat(full_file_path, &st) == 0) {
                if (st.st_size < 1024) {
                    snprintf(file_size, sizeof(file_size), "%ld B", st.st_size);
                } else if (st.st_size < 1024 * 1024) {
                    long kb = st.st_size / 1024;
                    long kb_frac = ((st.st_size % 1024) * 10) / 1024;
                    snprintf(file_size, sizeof(file_size), "%ld.%ld KB", kb, kb_frac);
                } else {
                    long mb = st.st_size / (1024 * 1024);
                    long mb_frac = ((st.st_size % (1024 * 1024)) * 10) / (1024 * 1024);
                    snprintf(file_size, sizeof(file_size), "%ld.%ld MB", mb, mb_frac);
                }

                written = snprintf(line, LINE_SIZE,
                                   "<li class=\"file\"><a href=\"/file%s\" download>%s</a> (%s) "
                                   "<a href=\"/delete?file=%s\" class=\"delete\" onclick=\"return confirm('Delete this file?')\">Delete</a></li>",
                                   file_path, entry->d_name, file_size, file_path);
                if (written > 0 && (size_t)written < LINE_SIZE) {
                    size_t line_len = (size_t)written;
                    if (output_pos + line_len < output_capacity) {
                        memcpy(output_buffer + output_pos, line, line_len + 1);
                        output_pos += line_len;
                    } else {
                        ESP_LOGW(TAG, "Output buffer full, truncating file list");
                        free(full_file_path);
                        free(file_path);
                        break;
                    }
                }
            }
        }

        free(full_file_path);
        free(file_path);
        listed_count++;
    }
    free(line);

    written = snprintf(output_buffer + output_pos, output_capacity - output_pos, "</ul>");
    if (written < 0 || (size_t)written >= output_capacity - output_pos) {
        // Ensure output is always valid HTML.
        if (output_capacity > 6) {
            memcpy(output_buffer + output_capacity - 6, "</ul>", 6);
        }
    }

    closedir(dir);
    free(full_path);
    ESP_LOGI(TAG, "Listed %u entries for %s", (unsigned)listed_count, safe_dir_path);
    sd_log_stack_watermark("list_files_end");
    return output_buffer;
}

// Get file info
esp_err_t sd_card_get_file_info(const char* path, sd_card_file_info_t* file_info) {
    if (!sd_mounted || file_info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    char full_path[1024]; // Increased buffer size to prevent truncation
    if (snprintf(full_path, sizeof(full_path), "%s%s", SD_CARD_MOUNT_POINT, path) >= sizeof(full_path)) {
        ESP_LOGE(TAG, "Path too long: %s", path);
        return ESP_ERR_INVALID_ARG;
    }
    
    struct stat st;
    if (stat(full_path, &st) != 0) {
        return ESP_FAIL;
    }
    
    // Extract filename from path
    const char* filename = strrchr(path, '/');
    if (filename) {
        filename++; // Skip the '/'
    } else {
        filename = path;
    }
    
    strncpy(file_info->name, filename, sizeof(file_info->name) - 1);
    file_info->name[sizeof(file_info->name) - 1] = '\0';
    
    file_info->is_directory = S_ISDIR(st.st_mode);
    file_info->size = st.st_size;
    file_info->modified_time = st.st_mtime;
    
    return ESP_OK;
}

// Get directory contents
esp_err_t sd_card_get_directory_contents(const char* dir_path, sd_card_file_info_t** files, int* file_count) {
    if (!sd_mounted || files == NULL || file_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    DIR* dir = sd_card_open_directory(dir_path);
    if (!dir) {
        return ESP_FAIL;
    }
    
    // Count files first
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] != '.') {
            count++;
        }
    }
    
    // Allocate memory for file info array
    *files = malloc(count * sizeof(sd_card_file_info_t));
    if (*files == NULL) {
        closedir(dir);
        return ESP_ERR_NO_MEM;
    }
    
    // Reset directory
    rewinddir(dir);
    
    // Fill file info array
    int index = 0;
    while ((entry = readdir(dir)) != NULL && index < count) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        
        char full_path[1024]; // Increased buffer size to prevent truncation
        if (snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name) >= sizeof(full_path)) {
            ESP_LOGW(TAG, "Path too long, skipping: %s/%s", dir_path, entry->d_name);
            continue;
        }
        
        if (sd_card_get_file_info(full_path, &(*files)[index]) == ESP_OK) {
            index++;
        }
    }
    
    *file_count = index;
    closedir(dir);
    
    return ESP_OK;
}

// Format file size
char* sd_card_format_file_size(size_t size) {
    char* result = malloc(32);
    if (result == NULL) {
        return NULL;
    }
    
    if (size < 1024) {
        snprintf(result, 32, "%zu B", size);
    } else if (size < 1024 * 1024) {
        size_t kb = size / 1024;
        size_t kb_frac = ((size % 1024) * 10) / 1024;
        snprintf(result, 32, "%zu.%zu KB", kb, kb_frac);
    } else if (size < 1024 * 1024 * 1024) {
        size_t mb = size / (1024 * 1024);
        size_t mb_frac = ((size % (1024 * 1024)) * 10) / (1024 * 1024);
        snprintf(result, 32, "%zu.%zu MB", mb, mb_frac);
    } else {
        size_t gb = size / (1024ULL * 1024ULL * 1024ULL);
        size_t gb_frac = ((size % (1024ULL * 1024ULL * 1024ULL)) * 10) / (1024ULL * 1024ULL * 1024ULL);
        snprintf(result, 32, "%zu.%zu GB", gb, gb_frac);
    }
    
    return result;
}

// Get free space
esp_err_t sd_card_get_free_space(size_t* free_bytes, size_t* total_bytes) {
    if (!sd_mounted || free_bytes == NULL || total_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t total = 0, free_b = 0;
    esp_err_t ret = sd_card_get_space(&total, &free_b);
    if (ret != ESP_OK) {
        return ret;
    }
    /* size_t is 32 bit here: clamp instead of wrapping on cards > 4 GB. */
    *free_bytes = free_b > SIZE_MAX ? SIZE_MAX : (size_t)free_b;
    *total_bytes = total > SIZE_MAX ? SIZE_MAX : (size_t)total;
    return ESP_OK;
}
