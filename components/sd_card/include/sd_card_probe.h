#ifndef SD_CARD_PROBE_H
#define SD_CARD_PROBE_H

/*
 * Detects how an SD card is laid out (partition table) and which file system
 * each volume carries, by reading raw sectors only. It does not depend on
 * ESP-IDF, so it can be tested on a PC against disk images.
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SD_SECTOR_SIZE   512
#define SD_MAX_VOLUMES   8

typedef enum {
    SD_TABLE_NONE = 0,  /* no partition table, file system starts at sector 0 */
    SD_TABLE_MBR,
    SD_TABLE_GPT,
    SD_TABLE_UNKNOWN,   /* sector 0 is neither a table nor a known boot sector */
} sd_table_t;

typedef enum {
    SD_FS_UNKNOWN = 0,
    SD_FS_EMPTY,        /* volume is blank (unformatted) */
    SD_FS_FAT12,
    SD_FS_FAT16,
    SD_FS_FAT32,
    SD_FS_EXFAT,
    SD_FS_NTFS,
    SD_FS_EXT,          /* ext2/3/4 */
} sd_fs_t;

typedef struct {
    uint8_t  number;    /* 0 = whole card, MBR 1-4 primary / 5+ logical, GPT 1+ */
    uint8_t  mbr_type;  /* MBR partition type byte, 0 for GPT or whole card */
    uint32_t start;     /* first sector on the card */
    uint32_t sectors;   /* length in sectors */
    sd_fs_t  fs;
} sd_volume_t;

typedef struct {
    sd_table_t  table;
    uint8_t     count;
    sd_volume_t vol[SD_MAX_VOLUMES];
} sd_layout_t;

/* Reads one 512 byte sector. Returns 0 on success. */
typedef int (*sd_read_fn)(void *ctx, uint32_t lba, uint8_t *buf);

/* Fills *out. buf must hold SD_SECTOR_SIZE bytes (DMA capable on the ESP).
 * Returns 0 on success, -1 when a sector could not be read. */
int sd_probe_layout(sd_read_fn read, void *ctx, uint32_t total_sectors,
                    uint8_t *buf, sd_layout_t *out);

const char *sd_fs_name(sd_fs_t fs);
const char *sd_table_name(sd_table_t table);

#ifdef __cplusplus
}
#endif

#endif // SD_CARD_PROBE_H
