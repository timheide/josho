/*
 * Internal interface between sd_card and the file system drivers that are not
 * FatFs (FAT/exFAT keep using ESP-IDF's own FAT VFS).
 *
 * A backend works on one volume and sees it as a block device whose sector 0
 * is the volume's first sector. sd_vfs.c turns a backend into a VFS at
 * SD_CARD_MOUNT_POINT, so the rest of the firmware keeps using open/read/
 * opendir/... regardless of the file system.
 *
 * Conventions: paths are UTF-8, '/' separated and relative to the volume
 * root ("/" = root). Functions return 0 (or a count) on success and a
 * negative errno on failure. Calls are serialised by sd_vfs.c.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>

typedef struct {
    int (*mount)(uint32_t sectors, bool read_only, void **vol);
    void (*unmount)(void *vol);
    bool (*is_read_only)(void *vol);
    int (*statfs)(void *vol, uint64_t *total_bytes, uint64_t *free_bytes);

    int (*open)(void *vol, const char *path, int flags, void **fh);
    ssize_t (*read)(void *fh, void *buf, size_t n);
    ssize_t (*write)(void *fh, const void *buf, size_t n);
    int64_t (*lseek)(void *fh, int64_t off, int whence);
    int (*close)(void *fh);
    int (*fstat)(void *fh, struct stat *st);
    int (*fsync)(void *fh);
    int (*ftruncate)(void *fh, uint64_t len);

    int (*stat)(void *vol, const char *path, struct stat *st);
    int (*unlink)(void *vol, const char *path);
    int (*rename)(void *vol, const char *src, const char *dst);
    int (*mkdir)(void *vol, const char *path);
    int (*rmdir)(void *vol, const char *path);
    int (*utime)(void *vol, const char *path, int64_t atime, int64_t mtime);

    int (*opendir)(void *vol, const char *path, void **dh);
    /* 1 = entry returned, 0 = end, < 0 = error. "." and ".." are skipped. */
    int (*readdir)(void *dh, char *name, size_t name_len, bool *is_dir);
    int (*closedir)(void *dh);
} sd_fs_backend_t;

/* Sector access to the volume being mounted (lba relative to the volume). */
int sd_card_vol_read(uint32_t lba, uint32_t count, void *buf);
int sd_card_vol_write(uint32_t lba, uint32_t count, const void *buf);

/* Register / remove the backend as VFS at SD_CARD_MOUNT_POINT. */
int  sd_vfs_register(const sd_fs_backend_t *be, void *vol, bool read_only);
void sd_vfs_unregister(void);

extern const sd_fs_backend_t sd_fs_ext4;
extern const sd_fs_backend_t sd_fs_ntfs;
