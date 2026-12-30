/*
 * Host test for the NTFS driver.
 *
 *   ntfs_test scripted <image> <expect_dir>
 *   ntfs_test random   <image> <expect_dir> <seed> <ops>
 *   ntfs_test safety   <image>
 *   ntfs_test readtree <image> <src_dir>   (image written by ntfs-3g tools)
 *   ntfs_test modify   <image> <expect_dir> (reads + edits a foreign image)
 *
 * Every mode keeps an in-memory model, compares the driver against it
 * after the operations and after a remount, and finally writes the model
 * as a plain directory tree to <expect_dir> so run.sh can compare it with
 * what ntfs-3g (ntfsls/ntfscat) sees.
 */
#define _GNU_SOURCE
#include "ntfs.h"
#include "../src/ntfs_int.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- heap accounting (linked with --wrap) ---------------------------- */
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
static size_t g_cur, g_peak, g_count;
#define HDR 16
void *__wrap_malloc(size_t n)
{
    uint8_t *p = __real_malloc(n + HDR);
    if (!p)
        return NULL;
    *(size_t *)p = n;
    g_cur += n;
    g_count++;
    if (g_cur > g_peak)
        g_peak = g_cur;
    return p + HDR;
}
void *__wrap_calloc(size_t a, size_t b)
{
    void *p = __wrap_malloc(a * b);
    if (p)
        memset(p, 0, a * b);
    return p;
}
void __wrap_free(void *p)
{
    if (!p)
        return;
    uint8_t *q = (uint8_t *)p - HDR;
    g_cur -= *(size_t *)q;
    __real_free(q);
}
void *__wrap_realloc(void *p, size_t n)
{
    if (!p)
        return __wrap_malloc(n);
    uint8_t *q = (uint8_t *)p - HDR;
    size_t old = *(size_t *)q;
    uint8_t *r = __real_realloc(q, n + HDR);
    if (!r)
        return NULL;
    *(size_t *)r = n;
    g_cur = g_cur - old + n;
    if (g_cur > g_peak)
        g_peak = g_cur;
    return r + HDR;
}

/* The test's own allocations bypass the accounting: the numbers then
 * describe the driver alone. */
#define malloc(n) __real_malloc(n)
#define calloc(a, b) __real_calloc(a, b)
#define realloc(p, n) __real_realloc(p, n)
#define free(p) __real_free(p)

/* ---- block device on an image file ----------------------------------- */
static int g_fd = -1;
static uint64_t g_writes, g_reads, g_wcalls, g_rcalls;
static int img_read(void *ctx, uint64_t s, uint32_t n, void *buf)
{
    (void)ctx;
    g_reads += n;
    g_rcalls++;
    return pread(g_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512 ? 0 : -1;
}
static int img_write(void *ctx, uint64_t s, uint32_t n, const void *buf)
{
    (void)ctx;
    g_writes += n;
    g_wcalls++;
    return pwrite(g_fd, buf, (size_t)n * 512, (off_t)s * 512) == (ssize_t)n * 512 ? 0 : -1;
}
static ntfs_blockdev_t g_bd;
static void open_image(const char *path)
{
    g_fd = open(path, O_RDWR);
    if (g_fd < 0) {
        perror(path);
        exit(2);
    }
    struct stat st;
    fstat(g_fd, &st);
    g_bd = (ntfs_blockdev_t){ NULL, img_read, img_write, 512, (uint64_t)st.st_size / 512 };
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = __real_malloc(n);
    memcpy(p, s, n);
    return p;
}
#define strdup xstrdup

static int g_fail;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
            if (++g_fail > 20)                                             \
                exit(1);                                                   \
        }                                                                  \
    } while (0)

/* ---- model ------------------------------------------------------------ */
typedef struct {
    char *path;     /* "/a/b" */
    bool dir;
    uint8_t *data;
    size_t size;
} mnode_t;
static mnode_t *M;
static int nM, capM;

static int ci_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y)
            return x - y;
        if (!x)
            return 0;
    }
}
static int m_find(const char *p)
{
    for (int i = 0; i < nM; i++)
        if (!ci_cmp(M[i].path, p))
            return i;
    return -1;
}
static int m_add(const char *p, bool dir)
{
    if (nM == capM) {
        capM = capM ? capM * 2 : 256;
        M = realloc(M, (size_t)capM * sizeof(*M));
    }
    M[nM] = (mnode_t){ strdup(p), dir, NULL, 0 };
    return nM++;
}
static void m_del(int i)
{
    free(M[i].path);
    free(M[i].data);
    M[i] = M[--nM];
}
static const char *base_of(const char *p) { return strrchr(p, '/') + 1; }
static void parent_of(const char *p, char *out)
{
    strcpy(out, p);
    char *s = strrchr(out, '/');
    if (s == out)
        strcpy(out, "/");
    else
        *s = 0;
}
static bool is_child(const char *dir, const char *p)
{
    char par[1024];
    parent_of(p, par);
    return !ci_cmp(par, dir);
}
static bool has_children(const char *dir)
{
    for (int i = 0; i < nM; i++)
        if (is_child(dir, M[i].path))
            return true;
    return false;
}

/* ---- random ----------------------------------------------------------- */
static uint64_t g_rng = 88172645463325252ull;
static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
static uint64_t rr(uint64_t n) { return n ? rnd() % n : 0; }

static unsigned g_counter;
static void rand_name(char *out)
{
    static const char *pool[] = { "a", "b", "c", "x", "y", "z", "0", "9", " ", "-", "_", "(", ")", ".",
                                  "\xc3\xa4", "\xc3\xa9", "\xc3\x9f", "\xe6\xbc\xa2", "\xe5\xad\x97",
                                  "\xf0\x9f\x98\x80", "~", "+", "!" };
    unsigned id = ++g_counter;
    int kind = (int)rr(10);
    if (kind == 0) {
        sprintf(out, "F%05u.TXT", id);
        return;
    }
    if (kind == 1) {
        sprintf(out, "Mixed%uCase", id);
        return;
    }
    int len = (int)rr(kind == 2 ? 180 : 24);
    char *p = out + sprintf(out, "n%u_", id);
    for (int i = 0; i < len; i++) {
        const char *s = pool[rr(sizeof(pool) / sizeof(pool[0]))];
        if (p - out + strlen(s) > 200) /* host fs mirror limit: 255 bytes UTF-8 */
            break;
        strcpy(p, s);
        p += strlen(s);
    }
    /* no trailing dot/space in generated names except rarely */
    while (p > out && (p[-1] == ' ' || p[-1] == '.'))
        *--p = 0;
    if (rr(40) == 0)
        strcpy(p, "end.");
}
static void fill(uint8_t *b, size_t n, uint64_t seed)
{
    uint64_t s = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        b[i] = (uint8_t)s;
    }
}
static size_t rand_size(void)
{
    int k = (int)rr(100);
    if (k < 35)
        return rr(800);
    if (k < 80)
        return 800 + rr(64 * 1024);
    if (k < 96)
        return 64 * 1024 + rr(1024 * 1024);
    return 1024 * 1024 + rr(3 * 1024 * 1024);
}

/* ---- driver helpers --------------------------------------------------- */
static ntfs_vol_t *V;
static void do_mount(bool ro)
{
    int r = ntfs_mount(&g_bd, ro, &V);
    if (r) {
        fprintf(stderr, "mount failed %d\n", r);
        exit(1);
    }
}
static void do_umount(void)
{
    int r = ntfs_umount(V);
    CHECK(r == 0, "umount %d", r);
    V = NULL;
}

static int write_file(const char *p, uint64_t off, const uint8_t *b, size_t n, int flags)
{
    ntfs_file_t *f;
    int r = ntfs_open(V, p, O_RDWR | flags, &f);
    if (r)
        return r;
    int64_t s = ntfs_seek(f, (int64_t)off, SEEK_SET);
    if (s < 0) {
        ntfs_close(f);
        return (int)s;
    }
    size_t done = 0;
    while (done < n) {
        size_t chunk = n - done > 32768 ? 32768 : n - done;
        int64_t w = ntfs_write(f, b + done, chunk);
        if (w < 0) {
            ntfs_close(f);
            return (int)w;
        }
        done += (size_t)w;
    }
    return ntfs_close(f);
}

static void verify_file(int i)
{
    ntfs_stat_t st;
    int r = ntfs_stat(V, M[i].path, &st);
    CHECK(r == 0, "stat %s: %d", M[i].path, r);
    if (r)
        return;
    CHECK(st.is_dir == M[i].dir, "type %s", M[i].path);
    if (M[i].dir)
        return;
    CHECK(st.size == M[i].size, "size %s: %llu != %zu", M[i].path, (unsigned long long)st.size, M[i].size);
    ntfs_file_t *f;
    r = ntfs_open(V, M[i].path, O_RDONLY, &f);
    CHECK(r == 0, "open %s: %d", M[i].path, r);
    if (r)
        return;
    uint8_t *b = malloc(M[i].size + 1);
    size_t got = 0;
    for (;;) {
        int64_t n = ntfs_read(f, b + got, M[i].size + 1 - got > 20000 ? 20000 : M[i].size + 1 - got);
        CHECK(n >= 0, "read %s: %lld", M[i].path, (long long)n);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (got > M[i].size)
            break;
    }
    CHECK(got == M[i].size, "read len %s: %zu != %zu", M[i].path, got, M[i].size);
    if (got == M[i].size && M[i].size)
        CHECK(!memcmp(b, M[i].data, M[i].size), "content %s", M[i].path);
    free(b);
    ntfs_close(f);
}

static void verify_dir(const char *dp)
{
    ntfs_dir_t *d;
    int r = ntfs_opendir(V, dp, &d);
    CHECK(r == 0, "opendir %s: %d", dp, r);
    if (r)
        return;
    int want = 0;
    for (int i = 0; i < nM; i++)
        if (is_child(dp, M[i].path))
            want++;
    char name[1024];
    ntfs_stat_t st;
    int got = 0;
    while ((r = ntfs_readdir(d, name, sizeof(name), &st)) == 1) {
        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", strcmp(dp, "/") ? dp : "", name);
        int k = m_find(full);
        CHECK(k >= 0 && !strcmp(base_of(M[k].path), name), "unexpected entry %s", full);
        if (k >= 0)
            CHECK(st.is_dir == M[k].dir, "readdir type %s", full);
        got++;
    }
    CHECK(r == 0, "readdir %s: %d", dp, r);
    CHECK(got == want, "dir %s: %d entries, want %d", dp, got, want);
    ntfs_closedir(d);
}

static void verify_all(const char *when)
{
    int f0 = g_fail;
    verify_dir("/");
    for (int i = 0; i < nM; i++) {
        verify_file(i);
        if (M[i].dir)
            verify_dir(M[i].path);
    }
    printf("  verify (%s): %d objects, %s\n", when, nM, g_fail == f0 ? "ok" : "ERRORS");
}

/* ---- expected tree for run.sh ----------------------------------------- */
static void write_expect(const char *dir)
{
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", dir, dir);
    if (system(cmd) != 0)
        exit(2);
    char lp[4096];
    snprintf(lp, sizeof(lp), "%s.list", dir);
    FILE *list = fopen(lp, "w");
    /* directories first (by path length) */
    for (int pass = 0; pass < 2; pass++)
        for (int len = 0; len < 4096; len++)
            for (int i = 0; i < nM; i++) {
                if ((int)strlen(M[i].path) != len || M[i].dir != (pass == 0))
                    continue;
                char p[4096];
                snprintf(p, sizeof(p), "%s%s", dir, M[i].path);
                fprintf(list, "%c\t%s\n", M[i].dir ? 'D' : 'F', M[i].path);
                if (M[i].dir) {
                    mkdir(p, 0755);
                } else {
                    FILE *f = fopen(p, "wb");
                    if (!f) {
                        perror(p);
                        exit(2);
                    }
                    if (M[i].size)
                        fwrite(M[i].data, 1, M[i].size, f);
                    fclose(f);
                }
            }
    fclose(list);
}

/* ---- operations on model + driver -------------------------------------- */
static int pick(bool dir)
{
    int n = 0;
    for (int i = 0; i < nM; i++)
        if (M[i].dir == dir)
            n++;
    if (!n)
        return -1;
    int k = (int)rr((uint64_t)n);
    for (int i = 0; i < nM; i++)
        if (M[i].dir == dir && k-- == 0)
            return i;
    return -1;
}
static void rand_dir(char *out)
{
    int i = rr(4) ? pick(true) : -1;
    strcpy(out, i < 0 ? "/" : M[i].path);
}
static void join(char *out, const char *dir, const char *name)
{
    sprintf(out, "%s/%s", strcmp(dir, "/") ? dir : "", name);
}

static int g_stat_enospc;

static void op_create(void)
{
    char d[1024], name[1024], p[2048];
    rand_dir(d);
    rand_name(name);
    join(p, d, name);
    if (strlen(p) > 900)
        return;
    size_t n = rand_size();
    uint8_t *b = malloc(n + 1);
    fill(b, n, rnd());
    int r = write_file(p, 0, b, n, O_CREAT | O_EXCL);
    if (r == -ENOSPC || r == -EFBIG) {
        g_stat_enospc++;
        /* the file exists with whatever got written; take it from the fs */
        int k = m_add(p, false);
        ntfs_stat_t st;
        if (ntfs_stat(V, p, &st) == 0) {
            M[k].size = (size_t)st.size;
            M[k].data = malloc(st.size + 1);
            ntfs_file_t *f;
            if (!ntfs_open(V, p, O_RDONLY, &f)) {
                ntfs_read(f, M[k].data, st.size);
                ntfs_close(f);
            }
        }
        free(b);
        return;
    }
    CHECK(r == 0, "create %s: %d", p, r);
    if (r) {
        free(b);
        return;
    }
    int k = m_add(p, false);
    M[k].data = b;
    M[k].size = n;
}

static void op_write(void)
{
    int i = pick(false);
    if (i < 0)
        return;
    uint64_t off = rr(M[i].size + 70000);
    size_t n = rr(4) ? rr(70000) : rr(600000);
    uint8_t *b = malloc(n + 1);
    fill(b, n, rnd());
    int r = write_file(M[i].path, off, b, n, 0);
    if (r == -ENOSPC || r == -EFBIG) {
        g_stat_enospc++;
        free(b);
        return;
    }
    CHECK(r == 0, "write %s: %d", M[i].path, r);
    if (!r) {
        size_t end = off + n;
        if (end > M[i].size) {
            M[i].data = realloc(M[i].data, end + 1);
            memset(M[i].data + M[i].size, 0, end - M[i].size);
            M[i].size = end;
        }
        memcpy(M[i].data + off, b, n);
    }
    free(b);
}

static void op_truncate(void)
{
    int i = pick(false);
    if (i < 0)
        return;
    size_t n = rr(2) ? rr(M[i].size + 1) : M[i].size + rr(200000);
    ntfs_file_t *f;
    int r = ntfs_open(V, M[i].path, O_RDWR, &f);
    CHECK(r == 0, "open %s: %d", M[i].path, r);
    if (r)
        return;
    r = ntfs_ftruncate(f, n);
    ntfs_close(f);
    if (r == -ENOSPC || r == -EFBIG) {
        g_stat_enospc++;
        return;
    }
    CHECK(r == 0, "truncate %s: %d", M[i].path, r);
    if (!r) {
        M[i].data = realloc(M[i].data, n + 1);
        if (n > M[i].size)
            memset(M[i].data + M[i].size, 0, n - M[i].size);
        M[i].size = n;
    }
}

static void op_unlink(void)
{
    int i = pick(false);
    if (i < 0)
        return;
    int r = ntfs_unlink(V, M[i].path);
    CHECK(r == 0, "unlink %s: %d", M[i].path, r);
    if (!r)
        m_del(i);
}

static void op_mkdir(void)
{
    char d[1024], name[1024], p[2048];
    rand_dir(d);
    rand_name(name);
    join(p, d, name);
    if (strlen(p) > 700)
        return;
    int r = ntfs_mkdir(V, p);
    CHECK(r == 0, "mkdir %s: %d", p, r);
    if (!r)
        m_add(p, true);
}

static void op_rmdir(void)
{
    int i = pick(true);
    if (i < 0)
        return;
    bool full = has_children(M[i].path);
    int r = ntfs_rmdir(V, M[i].path);
    CHECK(r == (full ? -ENOTEMPTY : 0), "rmdir %s: %d (full %d)", M[i].path, r, full);
    if (!r)
        m_del(i);
}

static void op_rename(void)
{
    bool dir = rr(4) == 0;
    int i = pick(dir);
    if (i < 0)
        return;
    char d[1024], name[1024], to[2048], from[1024];
    strcpy(from, M[i].path);
    rand_dir(d);
    if (dir) {
        size_t fl = strlen(from);
        if (!ci_cmp(d, from) || (!strncmp(d, from, fl) && d[fl] == '/')) {
            int r = 0;
            join(to, d, "x");
            r = ntfs_rename(V, from, to);
            CHECK(r == -EINVAL, "rename into itself %s -> %s: %d", from, to, r);
            return;
        }
    }
    int target = -1;
    if (!dir && rr(5) == 0) {
        target = pick(false);
        if (target == i)
            target = -1;
    }
    if (target >= 0) {
        strcpy(to, M[target].path);
    } else if (rr(6) == 0) {
        /* same name, other case */
        strcpy(to, from);
        char *b = strrchr(to, '/') + 1;
        for (; *b; b++)
            if (*b >= 'a' && *b <= 'z')
                *b -= 32;
            else if (*b >= 'A' && *b <= 'Z')
                *b += 32;
    } else {
        rand_name(name);
        join(to, d, name);
    }
    if (strlen(to) > 700)
        return;
    int r = ntfs_rename(V, from, to);
    CHECK(r == 0, "rename %s -> %s: %d", from, to, r);
    if (r)
        return;
    if (target >= 0) {
        m_del(target);
        i = m_find(from);
    }
    size_t fl = strlen(from);
    for (int k = 0; k < nM; k++) {
        if (k == i || (!strncmp(M[k].path, from, fl) && M[k].path[fl] == '/')) {
            char np[4096];
            snprintf(np, sizeof(np), "%s%s", to, M[k].path + fl);
            free(M[k].path);
            M[k].path = strdup(np);
        }
    }
}

static void op_case_lookup(void)
{
    int i = pick(false);
    if (i < 0)
        return;
    char p[2048];
    strcpy(p, M[i].path);
    for (char *b = p; *b; b++)
        if (*b >= 'a' && *b <= 'z')
            *b -= 32;
    ntfs_stat_t st;
    int r = ntfs_stat(V, p, &st);
    CHECK(r == 0 && st.size == M[i].size, "case-insensitive stat %s: %d", p, r);
}

/* ---- scenarios ---------------------------------------------------------- */
static void report(const char *what, clock_t t0)
{
    printf("  %s: %.2fs, heap now %zu B, peak %zu B, mallocs %zu, sectors r/w %llu/%llu\n", what,
           (double)(clock() - t0) / CLOCKS_PER_SEC, g_cur, g_peak, g_count,
           (unsigned long long)g_reads, (unsigned long long)g_writes);
}

static void scripted(void)
{
    clock_t t0 = clock();
    do_mount(false);
    CHECK(!ntfs_is_read_only(V), "mounted read-only");
    uint64_t tot, fr0, fr;
    ntfs_statfs(V, &tot, &fr0);
    /* sizes around the resident/non-resident boundary and cluster sizes */
    size_t sizes[] = { 0, 1, 100, 500, 700, 800, 1000, 4095, 4096, 4097, 65536, 100000, 1048576, 5000000 };
    char p[256];
    ntfs_mkdir(V, "/sizes");
    m_add("/sizes", true);
    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        sprintf(p, "/sizes/s%zu.bin", sizes[k]);
        uint8_t *b = malloc(sizes[k] + 1);
        fill(b, sizes[k], k + 1);
        int r = write_file(p, 0, b, sizes[k], O_CREAT | O_EXCL);
        CHECK(r == 0, "create %s: %d", p, r);
        int i = m_add(p, false);
        M[i].data = b;
        M[i].size = sizes[k];
    }
    /* grow a resident file step by step past the record size */
    sprintf(p, "/sizes/grow.txt");
    int gi = m_add(p, false);
    M[gi].data = malloc(1);
    for (int step = 0; step < 40; step++) {
        uint8_t chunk[97];
        fill(chunk, sizeof(chunk), 1000 + (uint64_t)step);
        int r = write_file(p, M[gi].size, chunk, sizeof(chunk), step ? 0 : O_CREAT);
        CHECK(r == 0, "grow step %d: %d", step, r);
        M[gi].data = realloc(M[gi].data, M[gi].size + sizeof(chunk));
        memcpy(M[gi].data + M[gi].size, chunk, sizeof(chunk));
        M[gi].size += sizeof(chunk);
    }
    verify_all("sizes");

    /* a big directory: forces root reparenting and several index levels */
    ntfs_mkdir(V, "/big");
    m_add("/big", true);
    int nbig = 2500;
    for (int k = 0; k < nbig; k++) {
        sprintf(p, "/big/entry_%05d_%s", (k * 7919) % nbig, "with_a_fairly_long_name_to_fill_index_blocks_quickly");
        uint8_t b[16];
        fill(b, sizeof(b), (uint64_t)k);
        int r = write_file(p, 0, b, (size_t)(k % 17), O_CREAT | O_EXCL);
        CHECK(r == 0, "big create %s: %d", p, r);
        int i = m_add(p, false);
        M[i].data = malloc(17);
        memcpy(M[i].data, b, 16);
        M[i].size = (size_t)(k % 17);
    }
    verify_all("big dir");
    /* delete two thirds in random order */
    for (int k = 0; k < nbig * 2 / 3; k++) {
        int i;
        do
            i = (int)rr((uint64_t)nM);
        while (M[i].dir || strncmp(M[i].path, "/big/", 5));
        int r = ntfs_unlink(V, M[i].path);
        CHECK(r == 0, "big unlink %s: %d", M[i].path, r);
        m_del(i);
    }
    verify_all("big dir after deletes");
    do_umount();
    do_mount(false);
    verify_all("remount");
    /* delete the rest, then the directory */
    for (int i = nM - 1; i >= 0; i--)
        if (!strncmp(M[i].path, "/big/", 5)) {
            int r = ntfs_unlink(V, M[i].path);
            CHECK(r == 0, "unlink %s: %d", M[i].path, r);
            m_del(i);
        }
    int r = ntfs_rmdir(V, "/big");
    CHECK(r == 0, "rmdir /big: %d", r);
    m_del(m_find("/big"));

    /* fragmentation: interleave small files, free every other one, then
     * write a big file into the holes */
    ntfs_mkdir(V, "/frag");
    m_add("/frag", true);
    for (int k = 0; k < 120; k++) {
        sprintf(p, "/frag/small%03d", k);
        uint8_t b[9000];
        fill(b, sizeof(b), 5000 + (uint64_t)k);
        write_file(p, 0, b, sizeof(b), O_CREAT);
        int i = m_add(p, false);
        M[i].data = malloc(sizeof(b));
        memcpy(M[i].data, b, sizeof(b));
        M[i].size = sizeof(b);
    }
    for (int k = 0; k < 120; k += 2) {
        sprintf(p, "/frag/small%03d", k);
        CHECK(ntfs_unlink(V, p) == 0, "unlink %s", p);
        m_del(m_find(p));
    }
    {
        size_t n = 300000;
        uint8_t *b = malloc(n);
        fill(b, n, 777);
        uint64_t save = V->alloc_hint;
        V->alloc_hint = 0; /* start allocating at the holes */
        r = write_file("/frag/fragmented.bin", 0, b, n, O_CREAT);
        (void)save;
        CHECK(r == 0, "fragmented write: %d", r);
        int i = m_add("/frag/fragmented.bin", false);
        M[i].data = b;
        M[i].size = n;
    }
    /* rename tests */
    ntfs_mkdir(V, "/ren");
    m_add("/ren", true);
    r = ntfs_rename(V, "/sizes/s4096.bin", "/ren/moved.bin");
    CHECK(r == 0, "rename move: %d", r);
    M[m_find("/sizes/s4096.bin")].path = strdup("/ren/moved.bin");
    r = ntfs_rename(V, "/ren/moved.bin", "/ren/MOVED.BIN");
    CHECK(r == 0, "rename case: %d", r);
    M[m_find("/ren/moved.bin")].path = strdup("/ren/MOVED.BIN");
    r = ntfs_rename(V, "/sizes/s100.bin", "/ren/MOVED.BIN");
    CHECK(r == 0, "rename replace: %d", r);
    m_del(m_find("/ren/MOVED.BIN"));
    M[m_find("/sizes/s100.bin")].path = strdup("/ren/MOVED.BIN");
    r = ntfs_rename(V, "/sizes", "/ren/sizes2");
    CHECK(r == 0, "rename dir: %d", r);
    for (int i = 0; i < nM; i++)
        if (!strncmp(M[i].path, "/sizes", 6)) {
            char np[512];
            snprintf(np, sizeof(np), "/ren/sizes2%s", M[i].path + 6);
            M[i].path = strdup(np);
        }
    r = ntfs_rename(V, "/ren", "/ren/sizes2/inside");
    CHECK(r == -EINVAL, "rename into own subtree: %d", r);
    /* error paths */
    ntfs_file_t *f;
    CHECK(ntfs_open(V, "/nope/x", O_RDONLY, &f) == -ENOENT, "open missing");
    CHECK(ntfs_open(V, "/ren", O_RDONLY, &f) == -EISDIR, "open dir");
    CHECK(ntfs_mkdir(V, "/ren") == -EEXIST, "mkdir exists");
    CHECK(ntfs_rmdir(V, "/ren") == -ENOTEMPTY, "rmdir nonempty");
    CHECK(ntfs_open(V, "/bad:name", O_CREAT | O_WRONLY, &f) == -EINVAL, "bad name");
    CHECK(ntfs_unlink(V, "/$MFT") == -EACCES || ntfs_unlink(V, "/$MFT") == -ENOENT, "unlink $MFT");
    verify_all("scripted end");
    ntfs_statfs(V, &tot, &fr);
    printf("  free before %llu, after %llu bytes\n", (unsigned long long)fr0, (unsigned long long)fr);
    report("scripted", t0);
    do_umount();
    do_mount(true);
    verify_all("read-only remount");
    do_umount();
}

static void random_ops(unsigned seed, int ops)
{
    clock_t t0 = clock();
    g_rng ^= seed * 0x9E3779B97F4A7C15ull;
    do_mount(false);
    for (int k = 0; k < ops; k++) {
        int w = (int)rr(100);
        if (w < 25) op_create();
        else if (w < 43) op_write();
        else if (w < 52) op_truncate();
        else if (w < 62) op_rename();
        else if (w < 72) op_unlink();
        else if (w < 82) op_mkdir();
        else if (w < 88) op_rmdir();
        else if (w < 93) op_case_lookup();
        else {
            int i = (int)rr((uint64_t)(nM ? nM : 1));
            if (i < nM)
                verify_file(i);
        }
        if (k % 500 == 499) {
            do_umount();
            do_mount(false);
            verify_all("periodic remount");
        }
    }
    verify_all("random end");
    printf("  ENOSPC/EFBIG results: %d\n", g_stat_enospc);
    report("random", t0);
    do_umount();
    do_mount(false);
    verify_all("remount");
    do_umount();
}


/* Heavy insert/delete churn in a few large directories. */
static void bigdir(unsigned seed, int ops)
{
    clock_t t0 = clock();
    g_rng ^= seed * 0x51AFD7ED558CCD1Dull;
    do_mount(false);
    const char *dirs[] = { "/d1", "/d2", "/d1/sub" };
    for (int k = 0; k < 3; k++) {
        CHECK(ntfs_mkdir(V, dirs[k]) == 0, "mkdir %s", dirs[k]);
        m_add(dirs[k], true);
    }
    for (int k = 0; k < ops; k++) {
        const char *d = dirs[rr(3)];
        if (rr(100) < 62) {
            char name[512], p[1024];
            int len = (int)rr(4) == 0 ? 120 + (int)rr(120) : 4 + (int)rr(40);
            int n = sprintf(name, "%08x", (unsigned)rnd());
            while (n < len)
                name[n++] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"[rr(64)];
            name[n] = 0;
            snprintf(p, sizeof(p), "%s/%s", d, name);
            if (m_find(p) >= 0)
                continue;
            ntfs_file_t *f;
            int r = ntfs_open(V, p, O_CREAT | O_EXCL | O_WRONLY, &f);
            CHECK(r == 0, "create %s: %d", p, r);
            if (r)
                continue;
            ntfs_close(f);
            m_add(p, false);
        } else {
            int cnt = 0;
            for (int i = 0; i < nM; i++)
                if (!M[i].dir && is_child(d, M[i].path))
                    cnt++;
            if (!cnt)
                continue;
            int pickn = (int)rr((uint64_t)cnt);
            for (int i = 0; i < nM; i++)
                if (!M[i].dir && is_child(d, M[i].path) && pickn-- == 0) {
                    int r = ntfs_unlink(V, M[i].path);
                    CHECK(r == 0, "unlink %s: %d", M[i].path, r);
                    if (!r)
                        m_del(i);
                    break;
                }
        }
        if (k % 2000 == 1999)
            verify_all("churn");
    }
    verify_all("churn end");
    /* delete while iterating (like rm -r): every second entry of /d2 */
    ntfs_dir_t *dh;
    CHECK(ntfs_opendir(V, "/d2", &dh) == 0, "opendir");
    char name[1024];
    int seen = 0, removed = 0;
    while (ntfs_readdir(dh, name, sizeof(name), NULL) == 1) {
        seen++;
        if (seen % 2) {
            char p[1200];
            snprintf(p, sizeof(p), "/d2/%s", name);
            int r = ntfs_unlink(V, p);
            CHECK(r == 0, "unlink during readdir %s: %d", p, r);
            if (!r) {
                m_del(m_find(p));
                removed++;
            }
        }
    }
    ntfs_closedir(dh);
    printf("  delete-while-iterating: %d seen, %d removed\n", seen, removed);
    verify_all("after iterate-delete");
    report("bigdir", t0);
    do_umount();
    do_mount(false);
    verify_all("remount");
    do_umount();
}


/* Build a file whose $DATA is split into three extents in the base record
 * and two extension records, described by a resident $ATTRIBUTE_LIST
 * (the layout Windows uses for heavily fragmented files). */
static void alist_build(void)
{
    do_mount(false);
    /* fragment the free space so the file gets many runs */
    char p[64];
    int64_t pad_start = V->alloc_hint;
    for (int k = 0; k < 80; k++) {
        sprintf(p, "/pad%02d", k);
        uint8_t b[6000];
        fill(b, sizeof(b), (uint64_t)k);
        write_file(p, 0, b, sizeof(b), O_CREAT);
    }
    for (int k = 0; k < 80; k += 2) {
        sprintf(p, "/pad%02d", k);
        ntfs_unlink(V, p);
    }
    V->alloc_hint = pad_start;
    size_t n = 400000;
    uint8_t *data = malloc(n);
    fill(data, n, 4242);
    CHECK(write_file("/alist.bin", 0, data, n, O_CREAT) == 0, "write alist.bin");
    ntfs_stat_t st;
    ntfs_stat(V, "/alist.bin", &st);
    int err = 0;
    ntfs_inode_t *ni = ni_get(V, st.inode, &err);
    uint8_t *rec = ni->rec;
    uint32_t doff = rec_find(rec, AT_DATA, NULL, 0, -1, 0);
    uint8_t *a = rec + doff;
    ntfs_rl_t rl = { 0 };
    rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, &rl);
    printf("  alist.bin: %zu runs\n", rl.n);
    CHECK(rl.n >= 6, "need a fragmented file (%zu runs)", rl.n);
    size_t c1 = rl.n / 3, c2 = 2 * rl.n / 3;
    int64_t v1 = rl.r[c1].vcn, v2 = rl.r[c2].vcn;
    uint64_t base_ref = MK_MREF(ni->mft_no, rd16(rec + MR_SEQ));

    /* extension records */
    uint64_t ext_no[2];
    uint16_t ext_seq[2], ext_inst[2];
    for (int e = 0; e < 2; e++) {
        CHECK(mft_alloc(V, &ext_no[e], &ext_seq[e]) == 0, "mft_alloc");
        uint8_t *x = calloc(1, V->rec_size);
        memcpy(x, "FILE", 4);
        wr16(x + MR_USA_OFS, 0x30);
        wr16(x + MR_USA_CNT, (uint16_t)(V->rec_size / 512 + 1));
        wr16(x + MR_SEQ, ext_seq[e]);
        uint16_t aofs = (uint16_t)ALIGN8(0x30 + 2 * (V->rec_size / 512 + 1));
        wr16(x + MR_ATTR_OFS, aofs);
        wr16(x + MR_FLAGS, MFT_REC_IN_USE);
        wr32(x + MR_ALLOC, V->rec_size);
        wr64(x + MR_BASE, base_ref);
        wr32(x + aofs, AT_END);
        wr32(x + MR_USED, aofs + 8u);
        /* $DATA extent */
        size_t from = e == 0 ? c1 : c2, to = e == 0 ? c2 : rl.n;
        ntfs_rl_t part = { 0 };
        for (size_t i = from; i < to; i++)
            rl_push(&part, rl.r[i].vcn, rl.r[i].lcn, rl.r[i].len);
        uint32_t mpsz = rl_encoded_size(&part, 0);
        uint32_t alen = ALIGN8(0x40 + mpsz);
        uint8_t *at = calloc(1, alen);
        wr32(at + AH_TYPE, AT_DATA);
        wr32(at + AH_LEN, alen);
        at[AH_NONRES] = 1;
        wr16(at + AH_NOFS, 0x40);
        wr64(at + AN_LVCN, (uint64_t)part.r[0].vcn);
        wr64(at + AN_HVCN, (uint64_t)(rl_vcn_end(&part) - 1));
        wr16(at + AN_MPOFS, 0x40);
        rl_encode(&part, 0, at + 0x40, alen - 0x40);
        uint32_t off;
        rec_insert_attr(x, at, alen, &off);
        ext_inst[e] = rd16(x + off + AH_INST);
        CHECK(mft_write(V, ext_no[e], x) == 0, "write ext");
        free(at);
        free(x);
        rl_free(&part);
    }
    /* base: shorten $DATA to the first extent */
    ntfs_rl_t first = { 0 };
    for (size_t i = 0; i < c1; i++)
        rl_push(&first, rl.r[i].vcn, rl.r[i].lcn, rl.r[i].len);
    uint32_t mpofs = rd16(a + AN_MPOFS);
    rec_resize_attr(rec, doff, ALIGN8(mpofs + rl_encoded_size(&first, 0)));
    a = rec + doff;
    rl_encode(&first, 0, a + mpofs, rd32(a + AH_LEN) - mpofs);
    wr64(a + AN_HVCN, (uint64_t)(v1 - 1));
    /* $ATTRIBUTE_LIST: every attribute of the file, sorted */
    uint8_t list[512];
    uint32_t ll = 0;
    for (uint32_t off = rd16(rec + MR_ATTR_OFS); rd32(rec + off) != AT_END; off += rd32(rec + off + AH_LEN)) {
        uint8_t *x = rec + off, *le = list + ll;
        memset(le, 0, 0x20);
        wr32(le, rd32(x));
        wr16(le + 4, 0x20);
        le[7] = 0x1A;
        wr64(le + 0x10, base_ref);
        wr16(le + 0x18, rd16(x + AH_INST));
        ll += 0x20;
        if (rd32(x) == AT_DATA) {
            for (int e = 0; e < 2; e++) {
                le = list + ll;
                memset(le, 0, 0x20);
                wr32(le, AT_DATA);
                wr16(le + 4, 0x20);
                le[7] = 0x1A;
                wr64(le + 8, (uint64_t)(e ? v2 : v1));
                wr64(le + 0x10, MK_MREF(ext_no[e], ext_seq[e]));
                wr16(le + 0x18, ext_inst[e]);
                ll += 0x20;
            }
        }
    }
    uint8_t at[0x18 + 512];
    memset(at, 0, sizeof(at));
    wr32(at + AH_TYPE, AT_ATTRIBUTE_LIST);
    wr32(at + AH_LEN, ALIGN8(0x18 + ll));
    wr16(at + AH_NOFS, 0x18);
    wr32(at + AR_VLEN, ll);
    wr16(at + AR_VOFS, 0x18);
    memcpy(at + 0x18, list, ll);
    CHECK(rec_insert_attr(rec, at, ALIGN8(0x18 + ll), NULL) == 0, "insert attribute list");
    CHECK(ni_write(ni) == 0, "write base");
    ni_put(ni);
    rl_free(&rl);
    rl_free(&first);
    int k = m_add("/alist.bin", false);
    M[k].data = data;
    M[k].size = n;
    for (int q = 1; q < 80; q += 2) {
        sprintf(p, "/pad%02d", q);
        int i = m_add(p, false);
        M[i].data = malloc(6000);
        fill(M[i].data, 6000, (uint64_t)q);
        M[i].size = 6000;
    }
    do_umount();
}

static void alist_use(void)
{
    do_mount(false);
    verify_all("attribute list file");
    int k = m_find("/alist.bin");
    /* in-place overwrite across all extents is supported */
    uint8_t buf[50000];
    fill(buf, sizeof(buf), 99);
    int r = write_file("/alist.bin", 300000, buf, sizeof(buf), 0);
    CHECK(r == 0, "overwrite in multi-extent file: %d", r);
    memcpy(M[k].data + 300000, buf, sizeof(buf));
    /* growing inside the last allocated cluster needs no new runs */
    r = write_file("/alist.bin", M[k].size, buf, 100, 0);
    CHECK(r == 0, "extend within allocation: %d", r);
    M[k].data = realloc(M[k].data, M[k].size + 100);
    memcpy(M[k].data + M[k].size, buf, 100);
    M[k].size += 100;
    /* growing the allocation is not supported (attribute list upkeep) */
    r = write_file("/alist.bin", M[k].size, buf, sizeof(buf), 0);
    CHECK(r == -EFBIG, "extend multi-extent file: %d", r);
    ntfs_file_t *f;
    CHECK(ntfs_open(V, "/alist.bin", O_RDWR, &f) == 0, "open");
    CHECK(ntfs_ftruncate(f, 1000) == -EFBIG, "shrink multi-extent file");
    ntfs_close(f);
    verify_all("after overwrite");
    do_umount();
}

static void alist_delete(void)
{
    do_mount(false);
    CHECK(ntfs_unlink(V, "/alist.bin") == 0, "unlink multi-extent file");
    do_umount();
}


static void bench(void)
{
    do_mount(false);
    size_t n = 16 * 1024 * 1024, chunk = 32768;
    uint8_t *b = malloc(chunk);
    fill(b, chunk, 1);
    uint64_t w0 = g_writes, wc0 = g_wcalls;
    ntfs_file_t *f;
    CHECK(ntfs_open(V, "/bench.bin", O_CREAT | O_WRONLY, &f) == 0, "open");
    for (size_t o = 0; o < n; o += chunk)
        CHECK(ntfs_write(f, b, chunk) == (int64_t)chunk, "write");
    ntfs_close(f);
    uint64_t ws = g_writes - w0, wc = g_wcalls - wc0;
    printf("  write 16 MiB in 32 KiB chunks: %llu sectors in %llu calls (%.2f%% overhead, avg %.1f KiB/call)\n",
           (unsigned long long)ws, (unsigned long long)wc, 100.0 * ((double)ws * 512 - n) / n, (double)ws * 512 / wc / 1024);
    uint64_t r0 = g_reads, rc0 = g_rcalls;
    CHECK(ntfs_open(V, "/bench.bin", O_RDONLY, &f) == 0, "open");
    for (size_t o = 0; o < n; o += chunk)
        CHECK(ntfs_read(f, b, chunk) == (int64_t)chunk, "read");
    ntfs_close(f);
    uint64_t rs = g_reads - r0, rcn = g_rcalls - rc0;
    printf("  read  16 MiB in 32 KiB chunks: %llu sectors in %llu calls (avg %.1f KiB/call)\n",
           (unsigned long long)rs, (unsigned long long)rcn, (double)rs * 512 / rcn / 1024);
    free(b);
    do_umount();
}

/* Read-only fallbacks: dirty flag, $LogFile in use, hiberfil.sys. */
static void safety(void)
{
    ntfs_file_t *f;
    do_mount(false);
    CHECK(!ntfs_is_read_only(V), "fresh image should mount rw");
    CHECK(ntfs_ro_reason(V) == NTFS_RO_NONE, "ro reason on rw mount");
    uint8_t hib[64] = "hibr";
    /* The dirty flag is only on disk while a change is in progress. */
    CHECK(!(V->vol_flags & 1), "flag set right after mount");
    write_file("/idle.bin", 0, hib, sizeof(hib), O_CREAT);
    CHECK(ntfs_mkdir(V, "/idledir") == 0, "mkdir idledir");
    CHECK(ntfs_rename(V, "/idle.bin", "/idledir/idle.bin") == 0, "rename idle");
    CHECK(ntfs_utime(V, "/idledir/idle.bin", 1700000000, 1700000000) == 0, "utime idle");
    CHECK(ntfs_unlink(V, "/idledir/idle.bin") == 0, "unlink idle");
    CHECK(ntfs_rmdir(V, "/idledir") == 0, "rmdir idle");
    CHECK(ntfs_mkdir(V, "/") == -EEXIST, "mkdir of root");
    CHECK(!(V->vol_flags & 1), "flag still set after finished changes");
    /* power loss while idle: drop the volume without umount -> stays clean */
    V = NULL;
    do_mount(false);
    CHECK(!ntfs_is_read_only(V), "volume unplugged while idle must mount rw");
    /* power loss during a write: a file is still open -> dirty flag stays */
    CHECK(ntfs_open(V, "/open.bin", O_CREAT | O_WRONLY, &f) == 0, "open for write");
    CHECK(ntfs_write(f, hib, sizeof(hib)) == (int64_t)sizeof(hib), "write open.bin");
    CHECK(V->vol_flags & 1, "flag not set while a file is open for writing");
    V = NULL;
    /* a dirty volume is still writable, and its flag is left alone */
    ntfs_mount(&g_bd, true, &V);
    CHECK(V->vol_flags & 1, "flag lost after interrupted write");
    ntfs_umount(V);
    do_mount(false);
    CHECK(!ntfs_is_read_only(V), "dirty volume must mount rw");
    CHECK(ntfs_was_dirty(V), "was_dirty not reported");
    write_file("/after.bin", 0, hib, sizeof(hib), O_CREAT);
    CHECK(ntfs_unlink(V, "/open.bin") == 0, "unlink open.bin");
    CHECK(V->vol_flags & 1, "foreign dirty flag cleared by a change");
    do_umount();
    ntfs_mount(&g_bd, true, &V);
    CHECK(V->vol_flags & 1, "foreign dirty flag cleared by umount");
    ntfs_umount(V);
    do_mount(false);
    write_file("/hiberfil.sys", 0, hib, sizeof(hib), O_CREAT);
    do_umount();
    /* clear the dirty flag by hand, keep hiberfil.sys */
    {
        int err = 0;
        ntfs_mount(&g_bd, true, &V);
        V->ro = false;
        ntfs_inode_t *ni = ni_get(V, 3, &err);
        uint32_t off = rec_find(ni->rec, AT_VOLUME_INFORMATION, NULL, 0, -1, 0);
        uint8_t *vi = rv_value(ni->rec + off);
        wr16(vi + 10, rd16(vi + 10) & ~1);
        ni_write(ni);
        ni_put(ni);
        V->ro = true;
        ntfs_umount(V);
    }
    do_mount(false);
    CHECK(ntfs_is_read_only(V), "hibernated volume must mount read-only");
    CHECK(ntfs_ro_reason(V) == NTFS_RO_HIBERNATED, "ro reason hibernated");
    do_umount();
    /* remove hiberfil.sys through a forced rw mount, then dirty the log */
    {
        ntfs_mount(&g_bd, true, &V);
        V->ro = false;
        CHECK(ntfs_unlink(V, "/hiberfil.sys") == 0, "unlink hiberfil");
        int err = 0;
        ntfs_inode_t *ni = ni_get(V, 2, &err);
        ntfs_attr_t na;
        na_open(&na, ni, AT_DATA, NULL, 0);
        uint8_t pg[4096];
        memset(pg, 0, sizeof(pg));
        memcpy(pg, "RSTR", 4);
        wr16(pg + 4, 0x1E);
        wr16(pg + 6, 9);
        wr32(pg + 0x10, 4096);
        wr32(pg + 0x14, 4096);
        wr16(pg + 0x18, 0x30);
        wr16(pg + 0x1A, 1);
        wr16(pg + 0x1C, 1);
        wr16(pg + 0x30 + 0x0C, 0); /* client in use */
        wr16(pg + 0x30 + 0x0E, 0); /* not clean */
        fixup_apply(pg, 4096, 512);
        na_write_raw(&na, 0, 4096, pg);
        na_close(&na);
        ni_put(ni);
        V->ro = true;
        ntfs_umount(V);
    }
    do_mount(false);
    CHECK(ntfs_is_read_only(V), "unclean $LogFile must mount read-only");
    CHECK(ntfs_ro_reason(V) == NTFS_RO_LOGFILE, "ro reason logfile");
    do_umount();
    /* mark the restart area clean -> rw again, and the log gets reset */
    {
        ntfs_mount(&g_bd, true, &V);
        V->ro = false;
        int err = 0;
        ntfs_inode_t *ni = ni_get(V, 2, &err);
        ntfs_attr_t na;
        na_open(&na, ni, AT_DATA, NULL, 0);
        uint8_t pg[4096];
        na_pread(&na, 0, 4096, pg);
        fixup_remove(pg, 4096, 512);
        wr16(pg + 0x30 + 0x0E, 2);
        fixup_apply(pg, 4096, 512);
        na_write_raw(&na, 0, 4096, pg);
        na_close(&na);
        ni_put(ni);
        V->ro = true;
        ntfs_umount(V);
    }
    do_mount(false);
    CHECK(!ntfs_is_read_only(V), "clean $LogFile should mount rw");
    do_umount();
    printf("  safety checks done\n");
}

/* Compare the image (written by ntfs-3g tools) with a source directory. */
static void load_tree(const char *src, const char *rel)
{
    char p[4096];
    snprintf(p, sizeof(p), "%s%s", src, rel);
    DIR *d = opendir(p);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char r2[4096], full[8192];
        snprintf(r2, sizeof(r2), "%s/%s", rel, e->d_name);
        snprintf(full, sizeof(full), "%s%s", src, r2);
        struct stat st;
        stat(full, &st);
        int k = m_add(r2, S_ISDIR(st.st_mode));
        if (S_ISDIR(st.st_mode)) {
            load_tree(src, r2);
        } else {
            M[k].size = (size_t)st.st_size;
            M[k].data = malloc(M[k].size + 1);
            FILE *f = fopen(full, "rb");
            if (fread(M[k].data, 1, M[k].size, f) != M[k].size)
                exit(2);
            fclose(f);
        }
    }
    if (d)
        closedir(d);
}


/* ======================================================================= */
/* fsck: independent structural checks (what chkdsk would look at)        */
/* ======================================================================= */
static int g_errs, g_warns;
#define FERR(...) do { if (g_errs++ < 25) { fprintf(stderr, "  fsck: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
static uint8_t *g_used;      /* cluster usage recomputed from runlists */
static uint64_t g_nused;

static void mark_runs(uint64_t rec, const uint8_t *a)
{
    ntfs_rl_t rl = { 0 };
    if (rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), (int64_t)rd64(a + AN_LVCN), &rl)) {
        FERR("rec %llu: bad mapping pairs", (unsigned long long)rec);
        return;
    }
    for (size_t i = 0; i < rl.n; i++) {
        if (rl.r[i].lcn < 0)
            continue;
        for (int64_t k = 0; k < rl.r[i].len; k++) {
            uint64_t c = (uint64_t)(rl.r[i].lcn + k);
            if (c >= V->nr_clusters) {
                FERR("rec %llu: cluster %llu beyond volume", (unsigned long long)rec, (unsigned long long)c);
                break;
            }
            if (g_used[c / 8] & (1 << (c % 8)))
                FERR("rec %llu: cluster %llu used twice", (unsigned long long)rec, (unsigned long long)c);
            g_used[c / 8] |= (uint8_t)(1 << (c % 8));
            g_nused++;
        }
    }
    int64_t hv = (int64_t)rd64(a + AN_HVCN), lv = (int64_t)rd64(a + AN_LVCN);
    if (rl_vcn_end(&rl) != hv + 1 && !(hv == -1 && rl.n == 0))
        FERR("rec %llu: highest_vcn %lld but runs end at %lld", (unsigned long long)rec, (long long)hv, (long long)rl_vcn_end(&rl));
    if (lv == 0) {
        uint64_t al = rd64(a + AN_ALLOC), ds = rd64(a + AN_DSIZE), is = rd64(a + AN_ISIZE);
        if (is > ds || ds > al)
            FERR("rec %llu: sizes init %llu data %llu alloc %llu", (unsigned long long)rec, (unsigned long long)is,
                 (unsigned long long)ds, (unsigned long long)al);
        if (!(rd16(a + AH_FLAGS) & AF_COMPRESSED) && hv + 1 == (int64_t)(al / V->cluster_size) && al % V->cluster_size)
            FERR("rec %llu: alloc not cluster aligned", (unsigned long long)rec);
    }
    rl_free(&rl);
}

typedef struct { int64_t vcn; int depth; } qitem_t;

/* Walk one directory index: ordering, structure, bitmap, entries. */
static void check_index(ntfs_inode_t *dir, int *leaf_depth_min, int *leaf_depth_max)
{
    ntfs_index_t ix;
    if (idx_open(&ix, dir)) {
        FERR("dir %llu: no index", (unsigned long long)dir->mft_no);
        return;
    }
    uint32_t roff = rec_find(dir->rec, AT_INDEX_ROOT, (const uint16_t[]){ '$', 'I', '3', '0' }, 4, -1, 0);
    uint8_t *ih0 = rv_value(dir->rec + roff) + IR_HDR;
    bool large = ih0[IH_FLAGS] & 1;
    if (large && !ix.has_ia)
        FERR("dir %llu: large index without $INDEX_ALLOCATION", (unsigned long long)dir->mft_no);
    uint64_t nblocks = ix.has_ia ? ix.ia.data_size / V->idx_size : 0;
    uint8_t *seen = calloc(1, nblocks / 8 + 8);
    qitem_t *q = malloc(sizeof(qitem_t) * (nblocks + 2));
    int qh = 0, qt = 0;
    q[qt++] = (qitem_t){ -1, 0 };
    uint8_t prev[NTFS_FN_MAX];
    *leaf_depth_min = 1000;
    *leaf_depth_max = -1;
    uint64_t entries = 0;
    while (qh < qt) {
        qitem_t it = q[qh++];
        uint8_t *ih, *pg = NULL;
        if (it.vcn < 0) {
            ih = rv_value(dir->rec + roff) + IR_HDR;
        } else {
            uint64_t blk = (uint64_t)it.vcn * V->idx_vcn_size / V->idx_size;
            if (blk >= nblocks) {
                FERR("dir %llu: child vcn %lld out of range", (unsigned long long)dir->mft_no, (long long)it.vcn);
                continue;
            }
            if (seen[blk / 8] & (1 << (blk % 8)))
                FERR("dir %llu: block %llu referenced twice", (unsigned long long)dir->mft_no, (unsigned long long)blk);
            seen[blk / 8] |= (uint8_t)(1 << (blk % 8));
            if (bmp_test(V, &ix.bm, blk) != 1)
                FERR("dir %llu: used block %llu not in $BITMAP", (unsigned long long)dir->mft_no, (unsigned long long)blk);
            int err = 0;
            pg = page_get(V, &ix.ia, it.vcn * (int64_t)V->idx_vcn_size / NTFS_PAGE_SIZE, true, false, &err);
            if (!pg) {
                FERR("dir %llu: block vcn %lld unreadable (%d)", (unsigned long long)dir->mft_no, (long long)it.vcn, err);
                continue;
            }
            if ((int64_t)rd64(pg + 0x10) != it.vcn)
                FERR("dir %llu: block vcn field mismatch", (unsigned long long)dir->mft_no);
            ih = pg + IB_HDR;
            if (rd32(ih + IH_LEN) > rd32(ih + IH_ALLOC) || rd32(ih + IH_ALLOC) != NTFS_PAGE_SIZE - IB_HDR)
                FERR("dir %llu: bad INDX header sizes", (unsigned long long)dir->mft_no);
        }
        bool internal = ih[IH_FLAGS] & 1;
        uint8_t *e = ih + rd32(ih + IH_ENTRIES), *end = ih + rd32(ih + IH_LEN);
        bool have_prev = false, saw_end = false;
        int n = 0;
        while (e < end) {
            uint16_t el = rd16(e + IE_LEN), fl = rd16(e + IE_FLAGS);
            if (el < 0x10 || el % 8 || e + el > end) {
                FERR("dir %llu: bad entry length", (unsigned long long)dir->mft_no);
                break;
            }
            if (!!(fl & IEF_NODE) != internal)
                FERR("dir %llu: entry node flag %d in %s node", (unsigned long long)dir->mft_no, !!(fl & IEF_NODE), internal ? "internal" : "leaf");
            if (fl & IEF_NODE)
                q[qt < (int)nblocks + 2 ? qt++ : qt - 1] = (qitem_t){ (int64_t)rd64(e + el - 8), it.depth + 1 };
            if (fl & IEF_END) {
                saw_end = true;
                if (e + el != end)
                    FERR("dir %llu: data after END", (unsigned long long)dir->mft_no);
                break;
            }
            n++;
            entries++;
            const uint8_t *k = e + IE_KEY;
            if (rd16(e + IE_KLEN) != fn_len(k) || ALIGN8(0x10u + fn_len(k)) + ((fl & IEF_NODE) ? 8u : 0u) != el)
                FERR("dir %llu: key/entry length mismatch", (unsigned long long)dir->mft_no);
            if (MREF_NO(rd64(k + FN_PARENT)) != dir->mft_no)
                FERR("dir %llu: entry parent ref %llu", (unsigned long long)dir->mft_no, (unsigned long long)MREF_NO(rd64(k + FN_PARENT)));
            if (have_prev && name_collate(V, (const uint16_t *)(prev + FN_NAME), prev[FN_NLEN],
                                          (const uint16_t *)(k + FN_NAME), k[FN_NLEN], true) >= 0)
                FERR("dir %llu: entries out of order", (unsigned long long)dir->mft_no);
            memcpy(prev, k, fn_len(k));
            have_prev = true;
            /* the target record must carry exactly this FILE_NAME */
            uint64_t mref = rd64(e + IE_MREF);
            int err = 0;
            ntfs_inode_t *ni = ni_get(V, MREF_NO(mref), &err);
            if (!ni) {
                FERR("dir %llu: entry -> unreadable record %llu", (unsigned long long)dir->mft_no, (unsigned long long)MREF_NO(mref));
            } else {
                if (!(rd16(ni->rec + MR_FLAGS) & MFT_REC_IN_USE) || rd16(ni->rec + MR_SEQ) != MREF_SEQ(mref))
                    FERR("dir %llu: entry -> stale record %llu", (unsigned long long)dir->mft_no, (unsigned long long)MREF_NO(mref));
                bool found = false, dup_ok = false;
                for (uint32_t off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0); off;
                     off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, off)) {
                    uint8_t *f = rv_value(ni->rec + off);
                    if (fn_len(f) == fn_len(k) && !memcmp(f + FN_NAME - 2, k + FN_NAME - 2, fn_len(k) - FN_NAME + 2) &&
                        MREF_NO(rd64(f)) == dir->mft_no) {
                        found = true;
                        dup_ok = !memcmp(f, k, fn_len(k));
                    }
                }
                if (!found)
                    FERR("dir %llu: entry without matching $FILE_NAME in record %llu", (unsigned long long)dir->mft_no, (unsigned long long)ni->mft_no);
                else if (!dup_ok && ni->mft_no >= 16) {
                    g_warns++;
                }
                ni_put(ni);
            }
            e += el;
        }
        if (!saw_end)
            FERR("dir %llu: node without END", (unsigned long long)dir->mft_no);
        if (it.vcn >= 0 && n == 0 && !internal)
            FERR("dir %llu: empty leaf block", (unsigned long long)dir->mft_no);
        if (!internal) {
            if (it.depth < *leaf_depth_min) *leaf_depth_min = it.depth;
            if (it.depth > *leaf_depth_max) *leaf_depth_max = it.depth;
        }
        if (pg)
            page_put(V, pg);
    }
    for (uint64_t b = 0; b < nblocks; b++)
        if (bmp_test(V, &ix.bm, b) == 1 && !(seen[b / 8] & (1 << (b % 8))))
            FERR("dir %llu: block %llu marked used but unreachable", (unsigned long long)dir->mft_no, (unsigned long long)b);
    if (!large && nblocks && ix.has_ia) {
        for (uint64_t b = 0; b < nblocks; b++)
            if (bmp_test(V, &ix.bm, b) == 1)
                FERR("dir %llu: small index with used blocks", (unsigned long long)dir->mft_no);
    }
    free(seen);
    free(q);
    idx_close(&ix);
}

static void fsck(void)
{
    do_mount(true);
    g_used = calloc(1, V->nr_clusters / 8 + 8);
    uint8_t *rec = malloc(V->rec_size), *mir = malloc(V->rec_size);
    uint64_t inuse = 0, dirs = 0, files = 0;
    int dmin = 1000, dmax = 0, unbalanced = 0;
    /* $MFTMirr == first records of $MFT (raw, with fixups) */
    for (uint32_t i = 0; i < V->mftmirr_recs; i++) {
        uint8_t *a = malloc(V->rec_size), *b = malloc(V->rec_size);
        int64_t lcn, cnt;
        rl_map(&V->mft_rl, (int64_t)((uint64_t)i * V->rec_size / V->cluster_size), &lcn, &cnt);
        if (pread(g_fd, a, V->rec_size, (off_t)(lcn * V->cluster_size + ((uint64_t)i * V->rec_size) % V->cluster_size)) < 0 ||
            pread(g_fd, b, V->rec_size, (off_t)(V->mftmirr_lcn * V->cluster_size + (uint64_t)i * V->rec_size)) < 0)
            FERR("read error");
        if (memcmp(a, b, V->rec_size))
            FERR("$MFTMirr record %u differs from $MFT", i);
        free(a);
        free(b);
    }
    for (uint64_t no = 0; no < V->mft_records; no++) {
        int bit = bmp_test(V, &V->mftbmp, no);
        int r = mft_read(V, no, rec);
        bool used = !r && (rd16(rec + MR_FLAGS) & MFT_REC_IN_USE);
        if (bit != used && no >= NTFS_FIRST_USER_MFT)
            FERR("record %llu: bitmap %d, in use %d", (unsigned long long)no, bit, used);
        if (!used)
            continue;
        inuse++;
        bool base = rd64(rec + MR_BASE) == 0;
        /* attribute layout */
        uint32_t off = rd16(rec + MR_ATTR_OFS), used_b = rd32(rec + MR_USED), prev_type = 0, nfn = 0;
        uint16_t next_inst = rd16(rec + MR_NEXT_INST);
        uint8_t inst_seen[8192 / 8] = { 0 };
        while (off + 8 <= used_b && rd32(rec + off) != AT_END) {
            uint8_t *a = rec + off;
            uint32_t t = rd32(a), l = rd32(a + AH_LEN);
            if (l < 0x18 || l % 8 || off + l > used_b) {
                FERR("record %llu: bad attribute length", (unsigned long long)no);
                break;
            }
            if (t < prev_type)
                FERR("record %llu: attributes not sorted (0x%x after 0x%x)", (unsigned long long)no, t, prev_type);
            prev_type = t;
            uint16_t in = rd16(a + AH_INST);
            if (in >= next_inst && no >= 16)
                FERR("record %llu: instance %u >= next %u", (unsigned long long)no, in, next_inst);
            if (in < 8192) {
                if (inst_seen[in / 8] & (1 << (in % 8)))
                    FERR("record %llu: duplicate instance %u", (unsigned long long)no, in);
                inst_seen[in / 8] |= (uint8_t)(1 << (in % 8));
            }
            if (a[AH_NONRES])
                mark_runs(no, a);
            else if (rd16(a + AR_VOFS) + rd32(a + AR_VLEN) > l)
                FERR("record %llu: resident value overflows", (unsigned long long)no);
            if (t == AT_FILE_NAME) {
                nfn++;
                uint8_t *f = rv_value(a);
                if (!(a[AR_RFLAGS] & 1))
                    FERR("record %llu: $FILE_NAME not marked indexed", (unsigned long long)no);
                if (no >= 16 && no != 5) {
                    /* parent index must contain this name */
                    int err = 0;
                    ntfs_inode_t *p = ni_get(V, MREF_NO(rd64(f)), &err);
                    if (!p || !(rd16(p->rec + MR_FLAGS) & MFT_REC_IS_DIR)) {
                        FERR("record %llu: parent %llu missing", (unsigned long long)no, (unsigned long long)MREF_NO(rd64(f)));
                    } else {
                        ntfs_index_t ix;
                        uint64_t mref;
                        uint8_t key[NTFS_FN_MAX];
                        if (idx_open(&ix, p) || idx_lookup(&ix, (const uint16_t *)(f + FN_NAME), f[FN_NLEN], &mref, key) ||
                            MREF_NO(mref) != no)
                            FERR("record %llu: name not found in parent %llu", (unsigned long long)no, (unsigned long long)p->mft_no);
                        idx_close(&ix);
                    }
                    if (p)
                        ni_put(p);
                }
            }
            off += l;
        }
        if (rd32(rec + off) != AT_END || off + 8 != used_b)
            FERR("record %llu: bytes_in_use %u, END at %u", (unsigned long long)no, used_b, off);
        if (!base)
            continue;
        if (no >= 16 && nfn != rd16(rec + MR_LINKS))
            FERR("record %llu: link count %u, %u $FILE_NAME", (unsigned long long)no, rd16(rec + MR_LINKS), nfn);
        if (rd16(rec + MR_FLAGS) & MFT_REC_IS_DIR) {
            dirs++;
            int err = 0;
            ntfs_inode_t *d = ni_get(V, no, &err);
            int mn = 0, mx = 0;
            check_index(d, &mn, &mx);
            if (mx > mn)
                unbalanced++;
            if (mn < dmin) dmin = mn;
            if (mx > dmax) dmax = mx;
            ni_put(d);
        } else {
            files++;
        }
    }
    /* cluster bitmap vs. recomputed usage */
    uint64_t missing = 0, orphan = 0;
    for (uint64_t c = 0; c < V->nr_clusters; c++) {
        int b = bmp_test(V, &V->clbmp, c);
        bool u = g_used[c / 8] & (1 << (c % 8));
        if (u && b != 1)
            missing++;
        if (!u && b == 1)
            orphan++;
    }
    /* the boot sector backup / $Boot and $BadClus quirks: $Boot covers cluster 0 */
    if (missing)
        FERR("%llu used clusters not marked in $Bitmap", (unsigned long long)missing);
    if (orphan)
        FERR("%llu clusters marked in $Bitmap but unused", (unsigned long long)orphan);
    if (V->vol_flags & 1)
        FERR("volume left dirty");
    printf("  fsck: %llu records in use (%llu dirs, %llu files), %d errors, %d stale dup-info, "
           "leaf depth %d..%d, %d dirs with uneven leaf depth\n",
           (unsigned long long)inuse, (unsigned long long)dirs, (unsigned long long)files, g_errs, g_warns,
           dmin == 1000 ? 0 : dmin, dmax, unbalanced);
    free(rec);
    free(mir);
    free(g_used);
    do_umount();
    if (g_errs)
        g_fail++;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: see source\n");
        return 2;
    }
    open_image(argv[2]);
    const char *mode = argv[1];
    if (!strcmp(mode, "scripted")) {
        scripted();
        write_expect(argv[3]);
    } else if (!strcmp(mode, "random")) {
        random_ops((unsigned)atoi(argv[4]), atoi(argv[5]));
        write_expect(argv[3]);
    } else if (!strcmp(mode, "bigdir")) {
        bigdir((unsigned)atoi(argv[4]), atoi(argv[5]));
        write_expect(argv[3]);
    } else if (!strcmp(mode, "alist-build")) {
        alist_build();
        write_expect(argv[3]);
    } else if (!strcmp(mode, "alist-use")) {
        load_tree(argv[3], "");
        alist_use();
        write_expect(argv[4]);
    } else if (!strcmp(mode, "alist-delete")) {
        alist_delete();
    } else if (!strcmp(mode, "bench")) {
        bench();
    } else if (!strcmp(mode, "fsck")) {
        fsck();
    } else if (!strcmp(mode, "safety")) {
        safety();
    } else if (!strcmp(mode, "readtree") || !strcmp(mode, "modify")) {
        load_tree(argv[3], "");
        do_mount(!strcmp(mode, "readtree"));
        verify_all("foreign image");
        if (!strcmp(mode, "modify")) {
            g_rng ^= 12345;
            for (int k = 0; k < 400; k++) {
                int w = (int)rr(100);
                if (w < 30) op_write();
                else if (w < 45) op_truncate();
                else if (w < 60) op_unlink();
                else if (w < 75) op_create();
                else if (w < 85) op_rename();
                else op_mkdir();
            }
            verify_all("foreign image modified");
            do_umount();
            do_mount(false);
            verify_all("remount");
            write_expect(argv[4]);
        }
        do_umount();
    }
    printf("RESULT %s: %s (heap peak %zu B, leak %zu B)\n", mode, g_fail ? "FAIL" : "PASS", g_peak, g_cur);
    return g_fail ? 1 : 0;
}
