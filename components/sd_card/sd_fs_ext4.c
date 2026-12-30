/*
 * ext2/3/4 backend on top of lwext4.
 *
 * lwext4 keeps global state (one registered device, one mount point "/e/"),
 * which is fine: there is one SD card. It does not maintain timestamps or
 * sensible permissions itself, so this adapter sets them.
 */
#include "sd_fs_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ext4.h"
#include "ext4_blockdev.h"
#include "ext4_inode.h"
#include "ext4_super.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "sd_ext4";

#define MP        "/e/"
#define DEV       "sd"
#define PATH_MAX_ 512

typedef struct {
    ext4_file f;
    bool dirty;
    char path[];
} e4_file_t;

static struct ext4_blockdev_iface s_iface;
static struct ext4_blockdev s_bd;
static uint8_t *s_phbuf;
static bool s_ro;
static bool s_journal;
static int s_vol_token; /* only its address is used as "vol" */

static int to_errno(int r) { return r > 0 ? -r : r; }

static int full_path(const char *path, char *out)
{
    /* path starts with '/', MP ends with '/' */
    int n = snprintf(out, PATH_MAX_, "/e%s", path);
    return (n < 0 || n >= PATH_MAX_) ? -ENAMETOOLONG : 0;
}

/* ---- block device ------------------------------------------------------ */

static int bd_open(struct ext4_blockdev *bd) { (void)bd; return EOK; }
static int bd_close(struct ext4_blockdev *bd) { (void)bd; return EOK; }

static int bd_read(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt)
{
    (void)bd;
    if (blk > UINT32_MAX) {
        ESP_LOGE(TAG, "read beyond 32 bit: %llu", (unsigned long long)blk);
        return EINVAL;
    }
    return sd_card_vol_read((uint32_t)blk, cnt, buf) == 0 ? EOK : EIO;
}

static int bd_write(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt)
{
    (void)bd;
    if (blk > UINT32_MAX) {
        ESP_LOGE(TAG, "write beyond 32 bit: %llu", (unsigned long long)blk);
        return EINVAL;
    }
    return sd_card_vol_write((uint32_t)blk, cnt, buf) == 0 ? EOK : EIO;
}

/* ---- mount ------------------------------------------------------------- */

static void e4_unmount(void *vol);

static int e4_mount(uint32_t sectors, bool read_only, void **vol)
{
    s_phbuf = heap_caps_malloc(512, MALLOC_CAP_DMA);
    if (!s_phbuf)
        return -ENOMEM;
    s_iface = (struct ext4_blockdev_iface){
        .open = bd_open,
        .bread = bd_read,
        .bwrite = bd_write,
        .close = bd_close,
        .ph_bsize = 512,
        .ph_bcnt = sectors,
        .ph_bbuf = s_phbuf,
    };
    s_bd = (struct ext4_blockdev){
        .bdif = &s_iface,
        .part_offset = 0,
        .part_size = (uint64_t)sectors * 512,
    };

    ESP_LOGD(TAG, "mount: %lu sectors", (unsigned long)sectors);
    int r = ext4_device_register(&s_bd, DEV);
    if (r != EOK) {
        free(s_phbuf);
        s_phbuf = NULL;
        return to_errno(r);
    }
    r = ext4_mount(DEV, MP, read_only);
    if (r != EOK) {
        ESP_LOGE(TAG, "ext4_mount failed: %d", r);
        ext4_device_unregister(DEV);
        free(s_phbuf);
        s_phbuf = NULL;
        return to_errno(r);
    }

    /* Read-only compat features lwext4 does not know force read-only. */
    struct ext4_sblock *sb = NULL;
    s_ro = read_only;
    if (ext4_get_sblock(MP, &sb) == EOK &&
        (ext4_get32(sb, features_read_only) & ~CONFIG_SUPPORTED_FRO_COM)) {
        ESP_LOGW(TAG, "Unsupported read-only features, mounting read-only");
        s_ro = true;
    }

    s_journal = false;
    if (!s_ro) {
        /* Replay a journal left behind by an unclean shutdown, then journal
         * our own changes. */
        r = ext4_recover(MP);
        ESP_LOGD(TAG, "ext4_recover -> %d", r);
        if (r != EOK && r != ENOTSUP) {
            ESP_LOGW(TAG, "Journal recovery failed (%d), mounting read-only", r);
            ext4_umount(MP);
            r = ext4_mount(DEV, MP, true);
            if (r != EOK) {
                ext4_device_unregister(DEV);
                free(s_phbuf);
                s_phbuf = NULL;
                return to_errno(r);
            }
            s_ro = true;
        } else {
            s_journal = (ext4_journal_start(MP) == EOK);
            ESP_LOGD(TAG, "journal %s", s_journal ? "started" : "not available");
            ext4_cache_write_back(MP, true);
        }
    }
    *vol = &s_vol_token;
    ESP_LOGI(TAG, "ext mounted (%s%s)", s_ro ? "read-only" : "read-write",
             s_journal ? ", journal" : "");
    return 0;
}

static void e4_unmount(void *vol)
{
    (void)vol;
    if (!s_ro) {
        ext4_cache_write_back(MP, false);
        if (s_journal)
            ext4_journal_stop(MP);
    }
    ext4_umount(MP);
    ext4_device_unregister(DEV);
    free(s_phbuf);
    s_phbuf = NULL;
}

static bool e4_is_read_only(void *vol)
{
    (void)vol;
    return s_ro;
}

static int e4_statfs(void *vol, uint64_t *total, uint64_t *free_b)
{
    (void)vol;
    struct ext4_mount_stats st;
    int r = ext4_mount_point_stats(MP, &st);
    if (r != EOK)
        return to_errno(r);
    *total = st.blocks_count * st.block_size;
    *free_b = st.free_blocks_count * st.block_size;
    return 0;
}

/* ---- metadata ---------------------------------------------------------- */

static void touch(const char *fp, bool created)
{
    uint32_t now = (uint32_t)time(NULL);
    ext4_mtime_set(fp, now);
    ext4_ctime_set(fp, now);
    if (created) {
        ext4_atime_set(fp, now);
        ext4_crtime_set(fp, now);
    }
}

static int fill_stat(const char *fp, struct stat *st)
{
    uint32_t ino;
    struct ext4_inode inode;
    struct ext4_sblock *sb;
    int r = ext4_raw_inode_fill(fp, &ino, &inode);
    if (r != EOK)
        return to_errno(r);
    if (ext4_get_sblock(MP, &sb) != EOK)
        return -EIO;

    memset(st, 0, sizeof(*st));
    uint32_t mode = ext4_inode_get_mode(sb, &inode);
    st->st_ino = ino;
    st->st_mode = mode;
    st->st_nlink = ext4_inode_get_links_cnt(&inode);
    uint64_t size = ext4_inode_get_size(sb, &inode);
    st->st_size = size > INT32_MAX ? INT32_MAX : (off_t)size;
    st->st_blksize = 4096;
    st->st_atime = ext4_inode_get_access_time(&inode);
    st->st_mtime = ext4_inode_get_modif_time(&inode);
    st->st_ctime = ext4_inode_get_change_inode_time(&inode);
    return 0;
}

static int e4_stat(void *vol, const char *path, struct stat *st)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    return r ? r : fill_stat(fp, st);
}

static bool is_dir(const char *fp)
{
    return ext4_inode_exist(fp, EXT4_DE_DIR) == EOK;
}

static int e4_unlink(void *vol, const char *path)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    if (is_dir(fp))
        return -EISDIR;
    return to_errno(ext4_fremove(fp));
}

static int e4_rename(void *vol, const char *src, const char *dst)
{
    (void)vol;
    char fs[PATH_MAX_], fd[PATH_MAX_];
    int r = full_path(src, fs);
    if (!r)
        r = full_path(dst, fd);
    if (r)
        return r;
    if (strcmp(fs, fd) == 0)
        return 0;
    const bool src_dir = is_dir(fs);
    /* POSIX: an existing target file is replaced. */
    if (ext4_inode_exist(fd, EXT4_DE_UNKNOWN) == EOK) {
        if (is_dir(fd) || src_dir)
            return -EEXIST;
        r = ext4_fremove(fd);
        if (r != EOK)
            return to_errno(r);
    }
    r = src_dir ? ext4_dir_mv(fs, fd) : ext4_frename(fs, fd);
    if (r == EOK)
        ext4_ctime_set(fd, (uint32_t)time(NULL));
    return to_errno(r);
}

static int e4_mkdir(void *vol, const char *path)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    if (ext4_inode_exist(fp, EXT4_DE_UNKNOWN) == EOK)
        return -EEXIST;
    r = ext4_dir_mk(fp);
    if (r != EOK)
        return to_errno(r);
    ext4_mode_set(fp, 0755);
    touch(fp, true);
    return 0;
}

static int e4_rmdir(void *vol, const char *path)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    if (!is_dir(fp))
        return -ENOTDIR;
    if (strcmp(fp, MP) == 0 || strcmp(fp, "/e") == 0)
        return -EBUSY;

    /* ext4_dir_rm deletes recursively; rmdir must only remove empty dirs. */
    ext4_dir *d = malloc(sizeof(*d));
    if (!d)
        return -ENOMEM;
    r = ext4_dir_open(d, fp);
    if (r != EOK) {
        free(d);
        return to_errno(r);
    }
    bool empty = true;
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(d)) != NULL) {
        if (!((e->name_length == 1 && e->name[0] == '.') ||
              (e->name_length == 2 && e->name[0] == '.' && e->name[1] == '.'))) {
            empty = false;
            break;
        }
    }
    ext4_dir_close(d);
    free(d);
    if (!empty)
        return -ENOTEMPTY;
    return to_errno(ext4_dir_rm(fp));
}

static int e4_utime(void *vol, const char *path, int64_t atime, int64_t mtime)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    r = ext4_atime_set(fp, (uint32_t)atime);
    if (r == EOK)
        r = ext4_mtime_set(fp, (uint32_t)mtime);
    return to_errno(r);
}

/* ---- files ------------------------------------------------------------- */

static int e4_open(void *vol, const char *path, int flags, void **fh)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    if (is_dir(fp))
        return -EISDIR;

    const bool existed = ext4_inode_exist(fp, EXT4_DE_REG_FILE) == EOK;
    if (existed && (flags & O_CREAT) && (flags & O_EXCL))
        return -EEXIST;

    size_t plen = strlen(fp) + 1;
    e4_file_t *f = calloc(1, sizeof(*f) + plen);
    if (!f)
        return -ENOMEM;
    memcpy(f->path, fp, plen);

    r = ext4_fopen2(&f->f, fp, flags & ~O_EXCL);
    if (r != EOK) {
        free(f);
        return to_errno(r);
    }
    if (!existed) {
        ext4_mode_set(fp, 0644);
        touch(fp, true);
    } else if (flags & O_TRUNC) {
        f->dirty = true;
    }
    *fh = f;
    return 0;
}

static ssize_t e4_read(void *fh, void *buf, size_t n)
{
    e4_file_t *f = fh;
    size_t rc = 0;
    int r = ext4_fread(&f->f, buf, n, &rc);
    return r == EOK ? (ssize_t)rc : to_errno(r);
}

static ssize_t e4_write(void *fh, const void *buf, size_t n)
{
    e4_file_t *f = fh;
    size_t wc = 0;
    int r = ext4_fwrite(&f->f, buf, n, &wc);
    if (wc)
        f->dirty = true;
    return r == EOK ? (ssize_t)wc : to_errno(r);
}

/* lwext4 can only shrink files; grow by writing zeros at the end. */
static int grow(e4_file_t *f, uint64_t size)
{
    static const uint8_t zeros[512];
    uint64_t cur = ext4_fsize(&f->f);
    int r = ext4_fseek(&f->f, (int64_t)cur, SEEK_SET);
    while (r == EOK && cur < size) {
        size_t n = (size - cur) < sizeof(zeros) ? (size_t)(size - cur) : sizeof(zeros);
        size_t wc = 0;
        r = ext4_fwrite(&f->f, zeros, n, &wc);
        if (r == EOK && wc == 0)
            r = ENOSPC;
        cur += wc;
    }
    if (cur != ext4_fsize(&f->f) || r != EOK)
        return to_errno(r ? r : EIO);
    f->dirty = true;
    return 0;
}

static int64_t e4_lseek(void *fh, int64_t off, int whence)
{
    e4_file_t *f = fh;
    int64_t base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (int64_t)ext4_ftell(&f->f); break;
    case SEEK_END: base = (int64_t)ext4_fsize(&f->f); break;
    default: return -EINVAL;
    }
    int64_t pos = base + off;
    if (pos < 0)
        return -EINVAL;
    /* lwext4 cannot seek past EOF; POSIX allows it (the gap reads as zeros). */
    if ((uint64_t)pos > ext4_fsize(&f->f)) {
        int r = grow(f, (uint64_t)pos);
        if (r)
            return r;
    }
    int r = ext4_fseek(&f->f, pos, SEEK_SET);
    return r == EOK ? pos : to_errno(r);
}

static int e4_close(void *fh)
{
    e4_file_t *f = fh;
    int r = ext4_fclose(&f->f);
    if (f->dirty) {
        touch(f->path, false);
        ext4_cache_flush(MP);
    }
    free(f);
    return to_errno(r);
}

static int e4_fstat(void *fh, struct stat *st)
{
    e4_file_t *f = fh;
    int r = fill_stat(f->path, st);
    if (r == 0) {
        uint64_t size = ext4_fsize(&f->f);
        st->st_size = size > INT32_MAX ? INT32_MAX : (off_t)size;
    }
    return r;
}

static int e4_fsync(void *fh)
{
    (void)fh;
    return to_errno(ext4_cache_flush(MP));
}

static int e4_ftruncate(void *fh, uint64_t len)
{
    e4_file_t *f = fh;
    if (len > ext4_fsize(&f->f)) {
        uint64_t pos = ext4_ftell(&f->f);
        int g = grow(f, len);
        ext4_fseek(&f->f, (int64_t)pos, SEEK_SET);
        return g;
    }
    int r = ext4_ftruncate(&f->f, len);
    if (r == EOK)
        f->dirty = true;
    return to_errno(r);
}

/* ---- directories ------------------------------------------------------- */

static int e4_opendir(void *vol, const char *path, void **dh)
{
    (void)vol;
    char fp[PATH_MAX_];
    int r = full_path(path, fp);
    if (r)
        return r;
    if (!is_dir(fp) && strcmp(path, "/") != 0)
        return ext4_inode_exist(fp, EXT4_DE_REG_FILE) == EOK ? -ENOTDIR : -ENOENT;
    ext4_dir *d = malloc(sizeof(*d));
    if (!d)
        return -ENOMEM;
    r = ext4_dir_open(d, fp);
    if (r != EOK) {
        free(d);
        return to_errno(r);
    }
    *dh = d;
    return 0;
}

static int e4_readdir(void *dh, char *name, size_t len, bool *dir)
{
    ext4_dir *d = dh;
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(d)) != NULL) {
        size_t n = e->name_length;
        if ((n == 1 && e->name[0] == '.') || (n == 2 && e->name[0] == '.' && e->name[1] == '.'))
            continue;
        if (n >= len)
            n = len - 1;
        memcpy(name, e->name, n);
        name[n] = '\0';
        *dir = (e->inode_type == EXT4_DE_DIR);
        return 1;
    }
    return 0;
}

static int e4_closedir(void *dh)
{
    ext4_dir *d = dh;
    int r = ext4_dir_close(d);
    free(d);
    return to_errno(r);
}

const sd_fs_backend_t sd_fs_ext4 = {
    .mount = e4_mount,
    .unmount = e4_unmount,
    .is_read_only = e4_is_read_only,
    .statfs = e4_statfs,
    .open = e4_open,
    .read = e4_read,
    .write = e4_write,
    .lseek = e4_lseek,
    .close = e4_close,
    .fstat = e4_fstat,
    .fsync = e4_fsync,
    .ftruncate = e4_ftruncate,
    .stat = e4_stat,
    .unlink = e4_unlink,
    .rename = e4_rename,
    .mkdir = e4_mkdir,
    .rmdir = e4_rmdir,
    .utime = e4_utime,
    .opendir = e4_opendir,
    .readdir = e4_readdir,
    .closedir = e4_closedir,
};
