/*
 * Small NTFS read/write driver for microcontrollers.
 *
 * Plain C99, no OS dependencies apart from malloc/free and time(). The
 * volume is accessed through ntfs_blockdev_t (one partition, sector 0 is
 * the NTFS boot sector). The library is not thread safe: serialize all
 * calls on one volume (the VFS adapter holds a mutex).
 *
 * All int returning functions return 0 (or a count) on success and a
 * negative errno value on failure.
 */
#ifndef NTFS_H
#define NTFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    int (*read)(void *ctx, uint64_t sector, uint32_t count, void *buf);         /* 0 ok */
    int (*write)(void *ctx, uint64_t sector, uint32_t count, const void *buf);  /* 0 ok */
    uint32_t sector_size;   /* 512 on SD cards */
    uint64_t sector_count;  /* size of the volume (partition) */
} ntfs_blockdev_t;

typedef struct ntfs_vol  ntfs_vol_t;
typedef struct ntfs_file ntfs_file_t;
typedef struct ntfs_dir  ntfs_dir_t;

typedef struct {
    uint64_t size;
    bool     is_dir;
    bool     read_only;
    int64_t  mtime, atime, ctime;   /* unix seconds */
    uint64_t inode;                 /* MFT record number */
} ntfs_stat_t;

/* Why a volume is read-only. */
typedef enum {
    NTFS_RO_NONE = 0,       /* mounted read/write */
    NTFS_RO_REQUESTED,      /* caller asked for read-only, or no write callback */
    NTFS_RO_VERSION,        /* NTFS older than 3.1 */
    NTFS_RO_LOGFILE,        /* $LogFile not clean (Windows fast startup) */
    NTFS_RO_HIBERNATED,     /* hiberfil.sys active */
} ntfs_ro_reason_t;

/* Mounts the volume. A read/write request silently falls back to read-only
 * when Windows hibernated / fast-started the volume ($LogFile not clean,
 * hiberfil.sys active) or the NTFS version is older than 3.1.
 * Check with ntfs_is_read_only() / ntfs_ro_reason().
 *
 * The dirty flag is only set on the card while a change is in progress
 * (a file is open for writing, or during mkdir / unlink / rename / ...)
 * and cleared again right after. Power loss on an idle volume therefore
 * leaves it clean; power loss in the middle of a write leaves it dirty.
 *
 * A volume that is already dirty at mount is still mounted read/write
 * (as ntfs-3g does). Its flag is then left alone, so Windows checks the
 * volume the next time it sees it. ntfs_was_dirty() reports that case. */
int  ntfs_mount(const ntfs_blockdev_t *bd, bool read_only, ntfs_vol_t **out);
bool ntfs_is_read_only(const ntfs_vol_t *v);
ntfs_ro_reason_t ntfs_ro_reason(const ntfs_vol_t *v);
bool ntfs_was_dirty(const ntfs_vol_t *v);
int  ntfs_umount(ntfs_vol_t *v);
int  ntfs_statfs(ntfs_vol_t *v, uint64_t *total_bytes, uint64_t *free_bytes);

int  ntfs_stat(ntfs_vol_t *v, const char *path, ntfs_stat_t *st);
int  ntfs_opendir(ntfs_vol_t *v, const char *path, ntfs_dir_t **out);
/* 1 = entry returned, 0 = end, < 0 error. st may be NULL; its size comes
 * from the directory index (may lag behind for files written by Windows). */
int  ntfs_readdir(ntfs_dir_t *d, char *name, size_t name_len, ntfs_stat_t *st);
int  ntfs_closedir(ntfs_dir_t *d);

/* flags: O_RDONLY/O_WRONLY/O_RDWR | O_CREAT | O_TRUNC | O_APPEND | O_EXCL */
int     ntfs_open(ntfs_vol_t *v, const char *path, int flags, ntfs_file_t **out);
int64_t ntfs_read(ntfs_file_t *f, void *buf, size_t n);
int64_t ntfs_write(ntfs_file_t *f, const void *buf, size_t n);
int64_t ntfs_seek(ntfs_file_t *f, int64_t off, int whence);
int     ntfs_ftruncate(ntfs_file_t *f, uint64_t len);
int     ntfs_fstat(ntfs_file_t *f, ntfs_stat_t *st);
int     ntfs_fsync(ntfs_file_t *f);
int     ntfs_close(ntfs_file_t *f);

int  ntfs_unlink(ntfs_vol_t *v, const char *path);
int  ntfs_mkdir(ntfs_vol_t *v, const char *path);
int  ntfs_rmdir(ntfs_vol_t *v, const char *path);
int  ntfs_rename(ntfs_vol_t *v, const char *from, const char *to);
int  ntfs_utime(ntfs_vol_t *v, const char *path, int64_t atime, int64_t mtime);

#ifdef __cplusplus
}
#endif

#endif /* NTFS_H */
