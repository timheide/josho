#include "sd_card_probe.h"

#include <string.h>

/* Partition table and boot sector parsing. Everything is little endian. */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static bool has_55aa(const uint8_t *s) { return s[510] == 0x55 && s[511] == 0xAA; }

static bool is_pow2(uint32_t v) { return v && !(v & (v - 1)); }

static bool all_zero(const uint8_t *s)
{
    for (int i = 0; i < SD_SECTOR_SIZE; i++) {
        if (s[i])
            return false;
    }
    return true;
}

/* FAT type from a boot sector, or SD_FS_UNKNOWN when the BPB is not sane.
 * The type follows from the cluster count (Microsoft FAT specification). */
static sd_fs_t fat_type(const uint8_t *s)
{
    if (!has_55aa(s))
        return SD_FS_UNKNOWN;
    if (s[0] != 0xEB && s[0] != 0xE9 && s[0] != 0xE8)
        return SD_FS_UNKNOWN;

    const uint32_t bps     = rd16(s + 11);
    const uint32_t spc     = s[13];
    const uint32_t rsvd    = rd16(s + 14);
    const uint32_t nfats   = s[16];
    const uint32_t rootent = rd16(s + 17);
    const uint32_t tot16   = rd16(s + 19);
    const uint32_t fat16   = rd16(s + 22);
    const uint32_t tot32   = rd32(s + 32);
    const uint32_t fat32   = rd32(s + 36);

    if (bps < 512 || bps > 4096 || !is_pow2(bps) || !is_pow2(spc) || rsvd == 0 ||
        nfats < 1 || nfats > 2)
        return SD_FS_UNKNOWN;

    const uint32_t fatsz  = fat16 ? fat16 : fat32;
    const uint32_t totsec = tot16 ? tot16 : tot32;
    const uint32_t rootsec = (rootent * 32 + bps - 1) / bps;
    const uint64_t meta = (uint64_t)rsvd + (uint64_t)nfats * fatsz + rootsec;
    if (fatsz == 0 || totsec <= meta)
        return SD_FS_UNKNOWN;

    const uint32_t clusters = (uint32_t)((totsec - meta) / spc);
    if (clusters < 4085)
        return SD_FS_FAT12;
    if (clusters < 65525)
        return SD_FS_FAT16;
    return SD_FS_FAT32;
}

/* File system in a boot sector alone (no extra reads). */
static sd_fs_t boot_sector_fs(const uint8_t *s)
{
    if (memcmp(s + 3, "EXFAT   ", 8) == 0)
        return SD_FS_EXFAT;
    if (memcmp(s + 3, "NTFS    ", 8) == 0)
        return SD_FS_NTFS;
    return fat_type(s);
}

/* File system of the volume starting at `start`. */
static int volume_fs(sd_read_fn read, void *ctx, uint32_t start, uint32_t sectors,
                     uint8_t *buf, sd_fs_t *out)
{
    if (read(ctx, start, buf) != 0)
        return -1;
    sd_fs_t fs = boot_sector_fs(buf);
    if (fs != SD_FS_UNKNOWN) {
        *out = fs;
        return 0;
    }
    const bool blank = all_zero(buf);

    /* ext2/3/4: superblock at byte 1024, magic 0xEF53 at offset 56. */
    if (sectors > 2) {
        if (read(ctx, start + 2, buf) != 0)
            return -1;
        if (rd16(buf + 56) == 0xEF53) {
            *out = SD_FS_EXT;
            return 0;
        }
    }
    *out = blank ? SD_FS_EMPTY : SD_FS_UNKNOWN;
    return 0;
}

static void add_volume(sd_layout_t *out, uint8_t number, uint8_t mbr_type,
                       uint32_t start, uint32_t sectors)
{
    if (out->count >= SD_MAX_VOLUMES)
        return;
    sd_volume_t *v = &out->vol[out->count++];
    v->number = number;
    v->mbr_type = mbr_type;
    v->start = start;
    v->sectors = sectors;
    v->fs = SD_FS_UNKNOWN;
}

static bool is_extended(uint8_t type)
{
    return type == 0x05 || type == 0x0F || type == 0x85;
}

static bool fits(uint64_t start, uint64_t sectors, uint32_t total)
{
    return start > 0 && sectors > 0 && (total == 0 || start + sectors <= total);
}

/* Logical partitions inside an extended partition (chain of EBRs). */
static int walk_ebr(sd_read_fn read, void *ctx, uint32_t ext_start, uint32_t total,
                    uint8_t *buf, sd_layout_t *out)
{
    uint32_t ebr = ext_start;
    uint8_t number = 5;
    for (int guard = 0; guard < 64 && out->count < SD_MAX_VOLUMES; guard++) {
        if (read(ctx, ebr, buf) != 0)
            return -1;
        if (!has_55aa(buf))
            break;
        const uint8_t *e1 = buf + 446;
        const uint8_t *e2 = buf + 462;
        const uint32_t next = rd32(e2 + 8);
        if (e1[4] != 0) {
            const uint64_t start = (uint64_t)ebr + rd32(e1 + 8);
            const uint32_t len = rd32(e1 + 12);
            if (start <= UINT32_MAX && fits(start, len, total))
                add_volume(out, number, e1[4], (uint32_t)start, len);
            number++;
        }
        if (!is_extended(e2[4]) || next == 0)
            break;
        ebr = ext_start + next;
    }
    return 0;
}

static int parse_mbr(sd_read_fn read, void *ctx, uint32_t total, uint8_t *buf, sd_layout_t *out)
{
    /* Copy the four entries first: buf is reused for the EBR walk. */
    uint8_t entries[4][16];
    memcpy(entries, buf + 446, sizeof(entries));

    for (int i = 0; i < 4; i++) {
        const uint8_t type = entries[i][4];
        const uint32_t start = rd32(&entries[i][8]);
        const uint32_t len = rd32(&entries[i][12]);
        if (type == 0 || !fits(start, len, total))
            continue;
        if (is_extended(type)) {
            if (walk_ebr(read, ctx, start, total, buf, out) != 0)
                return -1;
        } else {
            add_volume(out, (uint8_t)(i + 1), type, start, len);
        }
    }
    return 0;
}

static int parse_gpt(sd_read_fn read, void *ctx, uint32_t total, uint8_t *buf, sd_layout_t *out)
{
    if (read(ctx, 1, buf) != 0)
        return -1;
    if (memcmp(buf, "EFI PART", 8) != 0)
        return 1; /* protective MBR without GPT header */

    const uint64_t entry_lba = rd64(buf + 72);
    uint32_t count = rd32(buf + 80);
    const uint32_t esize = rd32(buf + 84);
    if (esize < 128 || esize > SD_SECTOR_SIZE || SD_SECTOR_SIZE % esize != 0 || entry_lba > UINT32_MAX)
        return 1;
    if (count > 128)
        count = 128;

    const uint32_t per_sector = SD_SECTOR_SIZE / esize;
    uint8_t number = 1;
    for (uint32_t i = 0; i < count && out->count < SD_MAX_VOLUMES; i++, number++) {
        if (i % per_sector == 0 && read(ctx, (uint32_t)entry_lba + i / per_sector, buf) != 0)
            return -1;
        const uint8_t *e = buf + (i % per_sector) * esize;
        static const uint8_t unused[16] = {0};
        if (memcmp(e, unused, 16) == 0)
            continue;
        const uint64_t first = rd64(e + 32);
        const uint64_t last = rd64(e + 40);
        if (last < first || last > UINT32_MAX)
            continue; /* beyond 2 TiB: not addressable here */
        if (fits(first, last - first + 1, total))
            add_volume(out, number, 0, (uint32_t)first, (uint32_t)(last - first + 1));
    }
    return 0;
}

int sd_probe_layout(sd_read_fn read, void *ctx, uint32_t total_sectors,
                    uint8_t *buf, sd_layout_t *out)
{
    memset(out, 0, sizeof(*out));
    if (read(ctx, 0, buf) != 0)
        return -1;

    /* A boot sector at sector 0 means no partition table ("superfloppy").
     * Checked first, as FatFs and Windows do. */
    sd_fs_t fs0 = boot_sector_fs(buf);
    if (fs0 != SD_FS_UNKNOWN) {
        out->table = SD_TABLE_NONE;
        add_volume(out, 0, 0, 0, total_sectors);
        out->vol[0].fs = fs0;
        return 0;
    }

    if (has_55aa(buf)) {
        bool protective = false;
        for (int i = 0; i < 4; i++) {
            if (buf[446 + i * 16 + 4] == 0xEE)
                protective = true;
        }
        int rc = 1;
        if (protective) {
            rc = parse_gpt(read, ctx, total_sectors, buf, out);
            if (rc < 0)
                return -1;
            if (rc == 0)
                out->table = SD_TABLE_GPT;
        }
        if (rc != 0) {
            if (read(ctx, 0, buf) != 0)
                return -1;
            out->table = SD_TABLE_MBR;
            if (parse_mbr(read, ctx, total_sectors, buf, out) != 0)
                return -1;
        }
    } else {
        /* Neither table nor boot sector: maybe ext without table, or blank. */
        out->table = SD_TABLE_NONE;
        add_volume(out, 0, 0, 0, total_sectors);
        if (volume_fs(read, ctx, 0, total_sectors, buf, &out->vol[0].fs) != 0)
            return -1;
        if (out->vol[0].fs == SD_FS_UNKNOWN)
            out->table = SD_TABLE_UNKNOWN;
        return 0;
    }

    for (uint8_t i = 0; i < out->count; i++) {
        if (volume_fs(read, ctx, out->vol[i].start, out->vol[i].sectors, buf, &out->vol[i].fs) != 0)
            return -1;
    }
    return 0;
}

const char *sd_fs_name(sd_fs_t fs)
{
    switch (fs) {
    case SD_FS_EMPTY: return "unformatted";
    case SD_FS_FAT12: return "FAT12";
    case SD_FS_FAT16: return "FAT16";
    case SD_FS_FAT32: return "FAT32";
    case SD_FS_EXFAT: return "exFAT";
    case SD_FS_NTFS:  return "NTFS";
    case SD_FS_EXT:   return "ext2/3/4";
    default:          return "unknown";
    }
}

const char *sd_table_name(sd_table_t table)
{
    switch (table) {
    case SD_TABLE_NONE: return "no table";
    case SD_TABLE_MBR:  return "MBR";
    case SD_TABLE_GPT:  return "GPT";
    default:            return "unknown";
    }
}
