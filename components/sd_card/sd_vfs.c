/*
 * VFS bridge: exposes a sd_fs_backend_t at SD_CARD_MOUNT_POINT.
 * All backend calls run under one recursive mutex; the backends (lwext4,
 * NTFS) keep global state and are not thread-safe on their own.
 */
#include "sd_fs_backend.h"
#include "sd_card.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <utime.h>
#include <time.h>

#include "esp_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "sd_vfs";

#define SD_VFS_MAX_FILES 8

typedef struct {
    DIR dir;            /* must be first: the VFS stores its index here */
    void *h;
    struct dirent de;
    long pos;
} sd_vfs_dir_t;

typedef struct {
    void *h;
    int flags;
} sd_vfs_fd_t;

static const sd_fs_backend_t *s_be;
static void *s_vol;
static bool s_ro;
static sd_vfs_fd_t s_fd[SD_VFS_MAX_FILES];
static SemaphoreHandle_t s_lock;

#define LOCK()   xSemaphoreTakeRecursive(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(s_lock)

static int fail(int r)
{
    errno = -r;
    return -1;
}

static const char *norm(const char *path)
{
    return (path && path[0]) ? path : "/";
}

static bool writes(int flags)
{
    return (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND));
}

static void *fd_handle(int fd)
{
    return (fd >= 0 && fd < SD_VFS_MAX_FILES) ? s_fd[fd].h : NULL;
}

/* ------------------------------------------------------------------------ */

static int v_open(const char *path, int flags, int mode)
{
    (void)mode;
    if (s_ro && writes(flags))
        return fail(-EROFS);
    LOCK();
    int fd = -1;
    for (int i = 0; i < SD_VFS_MAX_FILES; i++) {
        if (!s_fd[i].h) {
            fd = i;
            break;
        }
    }
    if (fd < 0) {
        UNLOCK();
        return fail(-ENFILE);
    }
    void *h = NULL;
    int r = s_be->open(s_vol, norm(path), flags, &h);
    if (r == 0) {
        s_fd[fd].h = h;
        s_fd[fd].flags = flags;
    }
    UNLOCK();
    return r < 0 ? fail(r) : fd;
}

static ssize_t v_read(int fd, void *dst, size_t size)
{
    LOCK();
    void *h = fd_handle(fd);
    ssize_t r = h ? s_be->read(h, dst, size) : -EBADF;
    UNLOCK();
    return r < 0 ? fail((int)r) : r;
}

static ssize_t v_write(int fd, const void *data, size_t size)
{
    LOCK();
    void *h = fd_handle(fd);
    ssize_t r = h ? s_be->write(h, data, size) : -EBADF;
    UNLOCK();
    return r < 0 ? fail((int)r) : r;
}

static ssize_t v_pread(int fd, void *dst, size_t size, off_t offset)
{
    LOCK();
    void *h = fd_handle(fd);
    ssize_t r = -EBADF;
    if (h) {
        int64_t old = s_be->lseek(h, 0, SEEK_CUR);
        r = old < 0 ? old : s_be->lseek(h, offset, SEEK_SET);
        if (r >= 0)
            r = s_be->read(h, dst, size);
        if (old >= 0)
            s_be->lseek(h, old, SEEK_SET);
    }
    UNLOCK();
    return r < 0 ? fail((int)r) : r;
}

static ssize_t v_pwrite(int fd, const void *src, size_t size, off_t offset)
{
    LOCK();
    void *h = fd_handle(fd);
    ssize_t r = -EBADF;
    if (h) {
        int64_t old = s_be->lseek(h, 0, SEEK_CUR);
        r = old < 0 ? old : s_be->lseek(h, offset, SEEK_SET);
        if (r >= 0)
            r = s_be->write(h, src, size);
        if (old >= 0)
            s_be->lseek(h, old, SEEK_SET);
    }
    UNLOCK();
    return r < 0 ? fail((int)r) : r;
}

static off_t v_lseek(int fd, off_t off, int whence)
{
    LOCK();
    void *h = fd_handle(fd);
    int64_t r = h ? s_be->lseek(h, off, whence) : -EBADF;
    UNLOCK();
    if (r < 0)
        return fail((int)r);
    if (r > INT32_MAX)
        return fail(-EOVERFLOW); /* off_t is 32 bit on this platform */
    return (off_t)r;
}

static int v_close(int fd)
{
    LOCK();
    void *h = fd_handle(fd);
    int r = h ? s_be->close(h) : -EBADF;
    if (h)
        s_fd[fd].h = NULL;
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_fstat(int fd, struct stat *st)
{
    LOCK();
    void *h = fd_handle(fd);
    int r = h ? s_be->fstat(h, st) : -EBADF;
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_fsync(int fd)
{
    LOCK();
    void *h = fd_handle(fd);
    int r = h ? s_be->fsync(h) : -EBADF;
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_ftruncate(int fd, off_t len)
{
    if (len < 0)
        return fail(-EINVAL);
    LOCK();
    void *h = fd_handle(fd);
    int r = h ? s_be->ftruncate(h, (uint64_t)len) : -EBADF;
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_fcntl(int fd, int cmd, int arg)
{
    (void)arg;
    if (!fd_handle(fd))
        return fail(-EBADF);
    if (cmd == F_GETFL)
        return s_fd[fd].flags;
    return fail(-ENOSYS);
}

static int v_stat(const char *path, struct stat *st)
{
    LOCK();
    int r = s_be->stat(s_vol, norm(path), st);
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_access(const char *path, int amode)
{
    struct stat st;
    if (v_stat(path, &st) != 0)
        return -1;
    if ((amode & W_OK) && s_ro)
        return fail(-EROFS);
    return 0;
}

#define RW_GUARD() do { if (s_ro) return fail(-EROFS); } while (0)

static int v_unlink(const char *path)
{
    RW_GUARD();
    LOCK();
    int r = s_be->unlink(s_vol, norm(path));
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_rename(const char *src, const char *dst)
{
    RW_GUARD();
    LOCK();
    int r = s_be->rename(s_vol, norm(src), norm(dst));
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_mkdir(const char *path, mode_t mode)
{
    (void)mode;
    RW_GUARD();
    LOCK();
    int r = s_be->mkdir(s_vol, norm(path));
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_rmdir(const char *path)
{
    RW_GUARD();
    LOCK();
    int r = s_be->rmdir(s_vol, norm(path));
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_truncate(const char *path, off_t len)
{
    RW_GUARD();
    if (len < 0)
        return fail(-EINVAL);
    LOCK();
    void *h = NULL;
    int r = s_be->open(s_vol, norm(path), O_WRONLY, &h);
    if (r == 0) {
        r = s_be->ftruncate(h, (uint64_t)len);
        int c = s_be->close(h);
        if (r == 0)
            r = c;
    }
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static int v_utime(const char *path, const struct utimbuf *times)
{
    RW_GUARD();
    int64_t now = time(NULL);
    int64_t at = times ? times->actime : now;
    int64_t mt = times ? times->modtime : now;
    LOCK();
    int r = s_be->utime(s_vol, norm(path), at, mt);
    UNLOCK();
    return r < 0 ? fail(r) : 0;
}

static DIR *v_opendir(const char *path)
{
    sd_vfs_dir_t *d = calloc(1, sizeof(*d));
    if (!d) {
        errno = ENOMEM;
        return NULL;
    }
    LOCK();
    int r = s_be->opendir(s_vol, norm(path), &d->h);
    UNLOCK();
    if (r < 0) {
        free(d);
        errno = -r;
        return NULL;
    }
    return &d->dir;
}

static int v_readdir_r(DIR *pdir, struct dirent *entry, struct dirent **out)
{
    sd_vfs_dir_t *d = (sd_vfs_dir_t *)pdir;
    bool is_dir = false;
    LOCK();
    int r = s_be->readdir(d->h, entry->d_name, sizeof(entry->d_name), &is_dir);
    UNLOCK();
    if (r <= 0) {
        *out = NULL;
        return r < 0 ? -r : 0;
    }
    entry->d_ino = 0;
    entry->d_type = is_dir ? DT_DIR : DT_REG;
    d->pos++;
    *out = entry;
    return 0;
}

static struct dirent *v_readdir(DIR *pdir)
{
    sd_vfs_dir_t *d = (sd_vfs_dir_t *)pdir;
    struct dirent *out = NULL;
    int err = v_readdir_r(pdir, &d->de, &out);
    if (err)
        errno = err;
    return out;
}

static long v_telldir(DIR *pdir)
{
    return ((sd_vfs_dir_t *)pdir)->pos;
}

static int v_closedir(DIR *pdir)
{
    sd_vfs_dir_t *d = (sd_vfs_dir_t *)pdir;
    LOCK();
    int r = s_be->closedir(d->h);
    UNLOCK();
    free(d);
    return r < 0 ? fail(r) : 0;
}

/* ------------------------------------------------------------------------ */

int sd_vfs_register(const sd_fs_backend_t *be, void *vol, bool read_only)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateRecursiveMutex();
        if (!s_lock)
            return -ENOMEM;
    }
    s_be = be;
    s_vol = vol;
    s_ro = read_only;
    memset(s_fd, 0, sizeof(s_fd));

    esp_vfs_t vfs = {
        .flags = ESP_VFS_FLAG_DEFAULT | (read_only ? ESP_VFS_FLAG_READONLY_FS : 0),
        .write = v_write,
        .lseek = v_lseek,
        .read = v_read,
        .pread = v_pread,
        .pwrite = v_pwrite,
        .open = v_open,
        .close = v_close,
        .fstat = v_fstat,
        .stat = v_stat,
        .unlink = v_unlink,
        .rename = v_rename,
        .opendir = v_opendir,
        .readdir = v_readdir,
        .readdir_r = v_readdir_r,
        .telldir = v_telldir,
        .closedir = v_closedir,
        .mkdir = v_mkdir,
        .rmdir = v_rmdir,
        .fcntl = v_fcntl,
        .fsync = v_fsync,
        .access = v_access,
        .truncate = v_truncate,
        .ftruncate = v_ftruncate,
        .utime = v_utime,
    };
    esp_err_t err = esp_vfs_register(SD_CARD_MOUNT_POINT, &vfs, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_vfs_register failed: %s", esp_err_to_name(err));
        s_be = NULL;
        return -EIO;
    }
    return 0;
}

void sd_vfs_unregister(void)
{
    if (!s_be)
        return;
    esp_vfs_unregister(SD_CARD_MOUNT_POINT);
    LOCK();
    /* Files the application forgot to close must not lose data. */
    for (int i = 0; i < SD_VFS_MAX_FILES; i++) {
        if (s_fd[i].h) {
            ESP_LOGW(TAG, "Closing leaked file descriptor %d", i);
            s_be->close(s_fd[i].h);
            s_fd[i].h = NULL;
        }
    }
    s_be = NULL;
    s_vol = NULL;
    UNLOCK();
}
