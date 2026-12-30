/*
 * NTFS backend on top of components/ntfs.
 *
 * The driver can silently fall back to read-only (Windows
 * hibernation / fast startup, unclean $LogFile, NTFS < 3.1);
 * sd_card_is_read_only() reports that to the UI and to MTP.
 */
#include "sd_fs_backend.h"

#include <errno.h>
#include <string.h>

#include "ntfs.h"
#include "esp_log.h"

static const char *TAG = "sd_ntfs";

static ntfs_blockdev_t s_bd;

static int bd_read(void *ctx, uint64_t sector, uint32_t count, void *buf)
{
    (void)ctx;
    if (sector > UINT32_MAX)
        return -EINVAL;
    return sd_card_vol_read((uint32_t)sector, count, buf);
}

static int bd_write(void *ctx, uint64_t sector, uint32_t count, const void *buf)
{
    (void)ctx;
    if (sector > UINT32_MAX)
        return -EINVAL;
    return sd_card_vol_write((uint32_t)sector, count, buf);
}

static void to_stat(const ntfs_stat_t *n, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino = (ino_t)n->inode;
    st->st_mode = n->is_dir ? (S_IFDIR | 0755) : (S_IFREG | (n->read_only ? 0444 : 0644));
    st->st_nlink = 1;
    st->st_size = n->size > INT32_MAX ? INT32_MAX : (off_t)n->size; /* off_t is 32 bit here */
    st->st_blksize = 4096;
    st->st_atime = (time_t)n->atime;
    st->st_mtime = (time_t)n->mtime;
    st->st_ctime = (time_t)n->ctime;
}

static int nt_mount(uint32_t sectors, bool read_only, void **vol)
{
    s_bd = (ntfs_blockdev_t){
        .ctx = NULL,
        .read = bd_read,
        .write = bd_write,
        .sector_size = 512,
        .sector_count = sectors,
    };
    ntfs_vol_t *v = NULL;
    int r = ntfs_mount(&s_bd, read_only, &v);
    if (r < 0) {
        ESP_LOGE(TAG, "ntfs_mount failed: %d", r);
        return r;
    }
    if (!read_only && ntfs_is_read_only(v)) {
        static const char *const why[] = {
            [NTFS_RO_NONE] = "?",
            [NTFS_RO_REQUESTED] = "requested",
            [NTFS_RO_VERSION] = "NTFS version older than 3.1",
            [NTFS_RO_LOGFILE] = "$LogFile not clean; shut Windows down fully (no fast startup)",
            [NTFS_RO_HIBERNATED] = "Windows is hibernated on this volume",
        };
        ESP_LOGW(TAG, "Volume mounted read-only: %s", why[ntfs_ro_reason(v)]);
    }
    if (ntfs_was_dirty(v))
        ESP_LOGW(TAG, "Volume is marked dirty (interrupted write?). Mounted anyway; "
                      "chkdsk /f on Windows checks and clears it.");
    *vol = v;
    return 0;
}

static void nt_unmount(void *vol)
{
    int r = ntfs_umount(vol);
    if (r < 0)
        ESP_LOGE(TAG, "ntfs_umount failed: %d", r);
}

static bool nt_is_read_only(void *vol) { return ntfs_is_read_only(vol); }

static int nt_statfs(void *vol, uint64_t *total, uint64_t *free_b)
{
    return ntfs_statfs(vol, total, free_b);
}

static int nt_open(void *vol, const char *path, int flags, void **fh)
{
    ntfs_file_t *f = NULL;
    int r = ntfs_open(vol, path, flags, &f);
    if (r == 0)
        *fh = f;
    return r;
}

static ssize_t nt_read(void *fh, void *buf, size_t n) { return (ssize_t)ntfs_read(fh, buf, n); }
static ssize_t nt_write(void *fh, const void *buf, size_t n) { return (ssize_t)ntfs_write(fh, buf, n); }
static int64_t nt_lseek(void *fh, int64_t off, int whence) { return ntfs_seek(fh, off, whence); }
static int nt_close(void *fh) { return ntfs_close(fh); }
static int nt_fsync(void *fh) { return ntfs_fsync(fh); }
static int nt_ftruncate(void *fh, uint64_t len) { return ntfs_ftruncate(fh, len); }

static int nt_fstat(void *fh, struct stat *st)
{
    ntfs_stat_t n;
    int r = ntfs_fstat(fh, &n);
    if (r == 0)
        to_stat(&n, st);
    return r;
}

static int nt_stat(void *vol, const char *path, struct stat *st)
{
    ntfs_stat_t n;
    int r = ntfs_stat(vol, path, &n);
    if (r == 0)
        to_stat(&n, st);
    return r;
}

static int nt_unlink(void *vol, const char *path) { return ntfs_unlink(vol, path); }
static int nt_rename(void *vol, const char *a, const char *b) { return ntfs_rename(vol, a, b); }
static int nt_mkdir(void *vol, const char *path) { return ntfs_mkdir(vol, path); }
static int nt_rmdir(void *vol, const char *path) { return ntfs_rmdir(vol, path); }

static int nt_utime(void *vol, const char *path, int64_t atime, int64_t mtime)
{
    return ntfs_utime(vol, path, atime, mtime);
}

static int nt_opendir(void *vol, const char *path, void **dh)
{
    ntfs_dir_t *d = NULL;
    int r = ntfs_opendir(vol, path, &d);
    if (r == 0)
        *dh = d;
    return r;
}

static int nt_readdir(void *dh, char *name, size_t len, bool *is_dir)
{
    ntfs_stat_t n;
    int r = ntfs_readdir(dh, name, len, &n);
    if (r == 1)
        *is_dir = n.is_dir;
    return r;
}

static int nt_closedir(void *dh) { return ntfs_closedir(dh); }

const sd_fs_backend_t sd_fs_ntfs = {
    .mount = nt_mount,
    .unmount = nt_unmount,
    .is_read_only = nt_is_read_only,
    .statfs = nt_statfs,
    .open = nt_open,
    .read = nt_read,
    .write = nt_write,
    .lseek = nt_lseek,
    .close = nt_close,
    .fstat = nt_fstat,
    .fsync = nt_fsync,
    .ftruncate = nt_ftruncate,
    .stat = nt_stat,
    .unlink = nt_unlink,
    .rename = nt_rename,
    .mkdir = nt_mkdir,
    .rmdir = nt_rmdir,
    .utime = nt_utime,
    .opendir = nt_opendir,
    .readdir = nt_readdir,
    .closedir = nt_closedir,
};
