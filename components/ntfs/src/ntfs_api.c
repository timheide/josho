/* NTFS public API: mount, paths, files, directories. */
#include "ntfs_int.h"

#include <fcntl.h>

#ifndef O_ACCMODE
#define O_ACCMODE (O_RDONLY | O_WRONLY | O_RDWR)
#endif

#define MFT_ROOT 5
static const uint16_t I30[4] = { '$', 'I', '3', '0' };

struct ntfs_file {
    ntfs_vol_t *vol;
    ntfs_inode_t *ni;
    ntfs_attr_t na;
    uint64_t pos;
    int flags;
    bool modified;
};

struct ntfs_dir {
    ntfs_vol_t *vol;
    ntfs_inode_t *ni;
    bool started;
    uint8_t last[NTFS_FN_MAX];
    uint8_t fn[NTFS_FN_MAX];
};

/* ======================================================================= */
/* small helpers                                                            */
/* ======================================================================= */
static uint8_t *find_value(ntfs_inode_t *ni, uint32_t type, uint32_t *vlen)
{
    uint32_t off = rec_find(ni->rec, type, NULL, 0, -1, 0);
    if (!off || ni->rec[off + AH_NONRES])
        return NULL;
    if (vlen)
        *vlen = rd32(ni->rec + off + AR_VLEN);
    return rv_value(ni->rec + off);
}

static bool ni_is_dir(ntfs_inode_t *ni)
{
    return rd16(ni->rec + MR_FLAGS) & MFT_REC_IS_DIR;
}

static uint32_t ni_fattr(ntfs_inode_t *ni)
{
    uint8_t *si = find_value(ni, AT_STANDARD_INFORMATION, NULL);
    return si ? rd32(si + SI_FATTR) : 0;
}

static uint64_t ni_mref(ntfs_inode_t *ni)
{
    return MK_MREF(ni->mft_no, rd16(ni->rec + MR_SEQ));
}

static int fill_stat(ntfs_vol_t *v, ntfs_inode_t *ni, ntfs_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->inode = ni->mft_no;
    st->is_dir = ni_is_dir(ni);
    uint8_t *si = find_value(ni, AT_STANDARD_INFORMATION, NULL);
    if (si) {
        st->ctime = ntfs_to_unix((int64_t)rd64(si + SI_CTIME));
        st->mtime = ntfs_to_unix((int64_t)rd64(si + SI_MTIME));
        st->atime = ntfs_to_unix((int64_t)rd64(si + SI_ATIME));
        st->read_only = (rd32(si + SI_FATTR) & FA_READONLY) != 0;
    }
    st->read_only |= v->ro;
    if (!st->is_dir) {
        ntfs_attr_t na;
        if (na_open(&na, ni, AT_DATA, NULL, 0) == 0) {
            st->size = na.data_size;
            na_close(&na);
        }
    }
    return 0;
}

/* Check that a name may be created (Win32 rules). */
static int name_check(const uint8_t *n16, int nlen)
{
    if (nlen <= 0)
        return -EINVAL;
    if (nlen == 1 && rd16(n16) == '.')
        return -EINVAL;
    if (nlen == 2 && rd16(n16) == '.' && rd16(n16 + 2) == '.')
        return -EINVAL;
    for (int i = 0; i < nlen; i++) {
        uint16_t c = rd16(n16 + 2 * i);
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|')
            return -EINVAL;
    }
    return 0;
}

/* Namespace for a new name: 8.3 upper case gives Win32+DOS, a trailing dot or
 * space (not valid in Win32) gives POSIX, everything else Win32. */
static uint8_t name_space(const uint8_t *n16, int nlen)
{
    uint16_t last = rd16(n16 + 2 * (nlen - 1));
    if (last == '.' || last == ' ')
        return FN_POSIX;
    int dot = -1, base = 0, ext = 0;
    for (int i = 0; i < nlen; i++) {
        uint16_t c = rd16(n16 + 2 * i);
        if (c == '.') {
            if (dot >= 0 || i == 0)
                return FN_WIN32;
            dot = i;
            continue;
        }
        bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  (c < 0x80 && strchr("!#$%&'()-@^_`{}~", (int)c));
        if (!ok)
            return FN_WIN32;
        if (dot < 0)
            base++;
        else
            ext++;
    }
    if (base < 1 || base > 8 || ext > 3 || (dot >= 0 && ext == 0))
        return FN_WIN32;
    return FN_WIN32_DOS;
}

/* ======================================================================= */
/* path resolution                                                          */
/* ======================================================================= */
static int lookup_child(ntfs_inode_t *dir, const uint16_t *n16, int nlen, uint64_t *mref, uint8_t *fn)
{
    ntfs_index_t ix;
    int r = idx_open(&ix, dir);
    if (r)
        return r;
    r = idx_lookup(&ix, n16, (uint32_t)nlen, mref, fn);
    idx_close(&ix);
    return r;
}

static ntfs_inode_t *get_ref(ntfs_vol_t *v, uint64_t mref, int *err)
{
    ntfs_inode_t *ni = ni_get(v, MREF_NO(mref), err);
    if (!ni)
        return NULL;
    uint16_t seq = MREF_SEQ(mref);
    if (!(rd16(ni->rec + MR_FLAGS) & MFT_REC_IN_USE) || (seq && rd16(ni->rec + MR_SEQ) != seq)) {
        ni_put(ni);
        *err = -EIO;
        return NULL;
    }
    return ni;
}

/* Next path component: returns the pointer after it; s and len describe it. */
static const char *next_comp(const char *p, const char **s, size_t *len)
{
    while (*p == '/')
        p++;
    *s = p;
    while (*p && *p != '/')
        p++;
    *len = (size_t)(p - *s);
    return p;
}

/* Resolve all but the last component. The last component is returned in
 * name (UTF-16LE bytes, NTFS_MAX_NAME units). nlen 0 means "the root". */
static int resolve_parent(ntfs_vol_t *v, const char *path, ntfs_inode_t **parent, uint8_t *name, int *nlen)
{
    int err = 0;
    ntfs_inode_t *cur = ni_get(v, MFT_ROOT, &err);
    if (!cur)
        return err;
    const char *s;
    size_t len;
    const char *p = next_comp(path, &s, &len);
    *nlen = 0;
    while (len) {
        const char *s2;
        size_t len2;
        const char *p2 = next_comp(p, &s2, &len2);
        if (len == 1 && s[0] == '.') {
            s = s2; len = len2; p = p2;
            continue;
        }
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            ni_put(cur);
            return -EINVAL;
        }
        int n = utf8_to_utf16(s, len, (uint16_t *)name, NTFS_MAX_NAME);
        if (n < 0) {
            ni_put(cur);
            return n;
        }
        if (len2 == 0) {
            *nlen = n;
            break;
        }
        if (!ni_is_dir(cur)) {
            ni_put(cur);
            return -ENOTDIR;
        }
        uint64_t mref;
        int r = lookup_child(cur, (const uint16_t *)name, n, &mref, NULL);
        ni_put(cur);
        if (r)
            return r;
        cur = get_ref(v, mref, &err);
        if (!cur)
            return err;
        s = s2; len = len2; p = p2;
    }
    if (!ni_is_dir(cur)) {
        ni_put(cur);
        return -ENOTDIR;
    }
    *parent = cur;
    return 0;
}

static int resolve(ntfs_vol_t *v, const char *path, ntfs_inode_t **out)
{
    ntfs_inode_t *p;
    uint8_t name[2 * NTFS_MAX_NAME];
    int nlen;
    int r = resolve_parent(v, path, &p, name, &nlen);
    if (r)
        return r;
    if (nlen == 0) {
        *out = p;
        return 0;
    }
    uint64_t mref;
    r = lookup_child(p, (const uint16_t *)name, nlen, &mref, NULL);
    ni_put(p);
    if (r)
        return r;
    *out = get_ref(v, mref, &r);
    return *out ? 0 : r;
}

/* ======================================================================= */
/* metadata updates                                                         */
/* ======================================================================= */

/* Copy times/sizes/attributes from the inode into every FILE_NAME attribute
 * and the matching index entries of the parent directories. */
static int sync_names_impl(ntfs_vol_t *v, ntfs_inode_t *ni, uint8_t *scratch)
{
    uint8_t *si = find_value(ni, AT_STANDARD_INFORMATION, NULL);
    if (!si)
        return -EIO;
    uint64_t alloc = 0, size = 0;
    bool dir = ni_is_dir(ni);
    if (!dir) {
        ntfs_attr_t na;
        if (na_open(&na, ni, AT_DATA, NULL, 0) == 0) {
            size = na.data_size;
            alloc = na.resident ? ALIGN8(na.data_size) : na.alloc_size;
            na_close(&na);
        }
    }
    uint32_t fattr = rd32(si + SI_FATTR) | (dir ? FA_DUP_DIR : 0);
    uint8_t *fn = scratch;
    int r = 0;
    for (uint32_t off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0); off;
         off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, off)) {
        uint8_t *f = rv_value(ni->rec + off);
        memcpy(f + FN_CTIME, si + SI_CTIME, 32);
        wr64(f + FN_ALLOC, alloc);
        wr64(f + FN_DSIZE, size);
        wr32(f + FN_FATTR, fattr);
    }
    r = ni_write(ni);
    if (r)
        return r;
    for (uint32_t off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0); off;
         off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, off)) {
        uint8_t *f = rv_value(ni->rec + off);
        uint32_t l = fn_len(f);
        memcpy(fn, f, l);
        int err = 0;
        ntfs_inode_t *p = ni_get(v, MREF_NO(rd64(fn + FN_PARENT)), &err);
        if (!p) {
            r = err;
            continue;
        }
        ntfs_index_t ix;
        int e = idx_open(&ix, p);
        if (!e) {
            e = idx_update(&ix, fn, l);
            idx_close(&ix);
        }
        if (e && !r)
            r = e;
        ni_put(p);
    }
    return r;
}

static int sync_names(ntfs_vol_t *v, ntfs_inode_t *ni)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = sync_names_impl(v, ni, scratch);
    free(scratch);
    return r_;
}

static void si_touch(ntfs_inode_t *ni, bool data)
{
    uint8_t *si = find_value(ni, AT_STANDARD_INFORMATION, NULL);
    if (!si)
        return;
    int64_t now = ntfs_now();
    if (data) {
        wr64(si + SI_MTIME, (uint64_t)now);
        wr32(si + SI_FATTR, rd32(si + SI_FATTR) | FA_ARCHIVE);
    }
    wr64(si + SI_CHTIME, (uint64_t)now);
    wr64(si + SI_ATIME, (uint64_t)now);
}

/* ======================================================================= */
/* creating and removing names                                              */
/* ======================================================================= */
static uint32_t build_fn(uint8_t *fn, ntfs_inode_t *parent, const uint8_t *n16, int nlen, uint8_t type,
                         const uint8_t *si, bool dir)
{
    memset(fn, 0, FN_NAME);
    wr64(fn + FN_PARENT, ni_mref(parent));
    if (si)
        memcpy(fn + FN_CTIME, si + SI_CTIME, 32);
    wr32(fn + FN_FATTR, dir ? FA_DUP_DIR : FA_ARCHIVE);
    fn[FN_NLEN] = (uint8_t)nlen;
    fn[FN_NTYPE] = type;
    memcpy(fn + FN_NAME, n16, 2u * (uint32_t)nlen);
    return FN_NAME + 2u * (uint32_t)nlen;
}

static int add_fn_attr_impl(uint8_t *rec, const uint8_t *fn, uint32_t fnlen, uint8_t *scratch)
{
    uint8_t *a = scratch;
    uint32_t len = ALIGN8(0x18 + fnlen);
    memset(a, 0, len);
    wr32(a + AH_TYPE, AT_FILE_NAME);
    wr32(a + AH_LEN, len);
    wr16(a + AH_NOFS, 0x18);
    wr32(a + AR_VLEN, fnlen);
    wr16(a + AR_VOFS, 0x18);
    a[AR_RFLAGS] = 1; /* indexed */
    memcpy(a + 0x18, fn, fnlen);
    return rec_insert_attr(rec, a, len, NULL);
}

static int add_fn_attr(uint8_t *rec, const uint8_t *fn, uint32_t fnlen)
{
    uint8_t *scratch = malloc(0x18 + NTFS_FN_MAX + 8);
    if (!scratch)
        return -ENOMEM;
    int r_ = add_fn_attr_impl(rec, fn, fnlen, scratch);
    free(scratch);
    return r_;
}

static void rec_format(ntfs_vol_t *v, uint8_t *b, uint16_t seq)
{
    memset(b, 0, v->rec_size);
    memcpy(b, "FILE", 4);
    uint16_t ucnt = (uint16_t)(v->rec_size / 512 + 1);
    wr16(b + MR_USA_OFS, 0x30);
    wr16(b + MR_USA_CNT, ucnt);
    wr16(b + 0x30, 1);
    wr16(b + MR_SEQ, seq);
    uint16_t aofs = (uint16_t)ALIGN8(0x30u + 2u * ucnt);
    wr16(b + MR_ATTR_OFS, aofs);
    wr32(b + aofs, AT_END);
    wr32(b + MR_USED, aofs + 8u);
    wr32(b + MR_ALLOC, v->rec_size);
}

static int create_inode_impl(ntfs_vol_t *v, ntfs_inode_t *parent, const uint8_t *n16, int nlen, bool dir, ntfs_inode_t **out, uint8_t *scratch)
{
    int r = name_check(n16, nlen);
    if (r)
        return r;
    uint64_t no;
    uint16_t seq;
    r = mft_alloc(v, &no, &seq);
    if (r)
        return r;
    uint8_t *rec = malloc(v->rec_size);
    if (!rec) {
        mft_free(v, no);
        return -ENOMEM;
    }
    rec_format(v, rec, seq);
    wr16(rec + MR_FLAGS, MFT_REC_IN_USE | (dir ? MFT_REC_IS_DIR : 0));
    wr16(rec + MR_LINKS, 1);

    /* $STANDARD_INFORMATION */
    uint8_t a[0x80];
    memset(a, 0, sizeof(a));
    wr32(a + AH_TYPE, AT_STANDARD_INFORMATION);
    wr32(a + AH_LEN, 0x60);
    wr16(a + AH_NOFS, 0x18);
    wr32(a + AR_VLEN, 72);
    wr16(a + AR_VOFS, 0x18);
    uint8_t *si = a + 0x18;
    int64_t now = ntfs_now();
    for (int i = 0; i < 4; i++)
        wr64(si + 8 * i, (uint64_t)now);
    wr32(si + SI_FATTR, dir ? 0 : FA_ARCHIVE);
    uint32_t psl = 0;
    uint8_t *psi = find_value(parent, AT_STANDARD_INFORMATION, &psl);
    if (psi && psl >= 0x38)
        wr32(si + SI_SECID, rd32(psi + SI_SECID));
    r = rec_insert_attr(rec, a, 0x60, NULL);

    /* $FILE_NAME */
    uint8_t *fn = scratch;
    uint32_t fnlen = build_fn(fn, parent, n16, nlen, name_space(n16, nlen), si, dir);
    if (!r)
        r = add_fn_attr(rec, fn, fnlen);

    memset(a, 0, sizeof(a));
    if (!dir) {
        wr32(a + AH_TYPE, AT_DATA);
        wr32(a + AH_LEN, 0x18);
        wr16(a + AH_NOFS, 0x18);
        wr16(a + AR_VOFS, 0x18);
        if (!r)
            r = rec_insert_attr(rec, a, 0x18, NULL);
    } else {
        wr32(a + AH_TYPE, AT_INDEX_ROOT);
        wr32(a + AH_LEN, 0x50);
        a[AH_NLEN] = 4;
        wr16(a + AH_NOFS, 0x18);
        wr32(a + AR_VLEN, 0x30);
        wr16(a + AR_VOFS, 0x20);
        for (int i = 0; i < 4; i++)
            wr16(a + 0x18 + 2 * i, I30[i]);
        uint8_t *ir = a + 0x20;
        wr32(ir + 0, AT_FILE_NAME);
        wr32(ir + 4, 1); /* COLLATION_FILE_NAME */
        wr32(ir + 8, v->idx_size);
        ir[12] = (uint8_t)(v->cluster_size <= v->idx_size ? v->idx_size / v->cluster_size : v->idx_size / 512);
        uint8_t *ih = ir + IR_HDR;
        wr32(ih + IH_ENTRIES, 0x10);
        wr32(ih + IH_LEN, 0x20);
        wr32(ih + IH_ALLOC, 0x20);
        wr16(ih + 0x10 + IE_LEN, 0x10);
        wr16(ih + 0x10 + IE_FLAGS, IEF_END);
        if (!r)
            r = rec_insert_attr(rec, a, 0x50, NULL);
    }
    if (!r)
        r = mft_write(v, no, rec);
    free(rec);
    if (r) {
        mft_free(v, no);
        return r;
    }
    ntfs_index_t ix;
    r = idx_open(&ix, parent);
    if (!r) {
        r = idx_insert(&ix, fn, fnlen, MK_MREF(no, seq));
        idx_close(&ix);
    }
    if (r) {
        mft_free(v, no);
        return r;
    }
    ntfs_inode_t *ni = ni_get(v, no, &r);
    if (!ni)
        return r;
    *out = ni;
    return 0;
}

static int create_inode(ntfs_vol_t *v, ntfs_inode_t *parent, const uint8_t *n16, int nlen, bool dir, ntfs_inode_t **out)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = create_inode_impl(v, parent, n16, nlen, dir, out, scratch);
    free(scratch);
    return r_;
}

/* Remove the name `fn` (as found in directory `parent`) from inode ni, plus
 * the paired DOS/Win32 name. Sets *last when no name is left. */
static int remove_name_impl(ntfs_vol_t *v, ntfs_inode_t *parent, ntfs_inode_t *ni, const uint8_t *fn, bool *last, uint8_t *scratch)
{
    (void)v;
    ntfs_index_t ix;
    int r = idx_open(&ix, parent);
    if (r)
        return r;
    uint8_t type = fn[FN_NTYPE];
    uint64_t pref = MREF_NO(rd64(fn + FN_PARENT));
    uint8_t *key = scratch;
    for (int pass = 0; pass < 4 && !r; pass++) {
        uint32_t off;
        bool found = false;
        for (off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0); off;
             off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, off)) {
            uint8_t *f = rv_value(ni->rec + off);
            if (MREF_NO(rd64(f + FN_PARENT)) != pref)
                continue;
            bool same = f[FN_NLEN] == fn[FN_NLEN] &&
                        !memcmp(f + FN_NAME, fn + FN_NAME, 2u * fn[FN_NLEN]);
            bool pair = (type == FN_WIN32 && f[FN_NTYPE] == FN_DOS) ||
                        (type == FN_DOS && f[FN_NTYPE] == FN_WIN32);
            if (same || pair) {
                found = true;
                break;
            }
        }
        if (!found)
            break;
        uint8_t *f = rv_value(ni->rec + off);
        memcpy(key, f, fn_len(f));
        r = idx_delete(&ix, key);
        if (r == -ENOENT)
            r = 0;
        if (r)
            break;
        rec_remove_attr(ni->rec, off);
        uint16_t links = rd16(ni->rec + MR_LINKS);
        if (links)
            wr16(ni->rec + MR_LINKS, (uint16_t)(links - 1));
    }
    idx_close(&ix);
    *last = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0) == 0;
    return r;
}

static int remove_name(ntfs_vol_t *v, ntfs_inode_t *parent, ntfs_inode_t *ni, const uint8_t *fn, bool *last)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = remove_name_impl(v, parent, ni, fn, last, scratch);
    free(scratch);
    return r_;
}


/* Bytes that remove_name() would free for this name. */
static uint32_t name_attr_bytes(ntfs_inode_t *ni, const uint8_t *fn)
{
    uint32_t total = 0;
    uint64_t pref = MREF_NO(rd64(fn + FN_PARENT));
    for (uint32_t off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0); off;
         off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, off)) {
        uint8_t *f = rv_value(ni->rec + off);
        if (MREF_NO(rd64(f + FN_PARENT)) != pref)
            continue;
        bool same = f[FN_NLEN] == fn[FN_NLEN] && !memcmp(f + FN_NAME, fn + FN_NAME, 2u * fn[FN_NLEN]);
        bool pair = (fn[FN_NTYPE] == FN_WIN32 && f[FN_NTYPE] == FN_DOS) ||
                    (fn[FN_NTYPE] == FN_DOS && f[FN_NTYPE] == FN_WIN32);
        if (same || pair)
            total += rd32(ni->rec + off + AH_LEN);
    }
    return total;
}

/* Make sure `need` bytes are free in the record (after `freed` bytes are
 * released): move resident file data or the directory index root out. */
static int make_room(ntfs_inode_t *ni, uint32_t need, uint32_t freed)
{
    if (rec_free_space(ni->rec) + freed >= need)
        return 0;
    int r;
    if (ni_is_dir(ni)) {
        ntfs_index_t ix;
        r = idx_open(&ix, ni);
        if (!r) {
            r = idx_compact_root(&ix);
            idx_close(&ix);
        }
    } else {
        ntfs_attr_t na;
        r = na_open(&na, ni, AT_DATA, NULL, 0);
        if (!r && na.resident)
            r = na_make_nonres(&na);
        na_close(&na);
    }
    if (r)
        return r;
    return rec_free_space(ni->rec) + freed >= need ? 0 : -ENOSPC;
}

static int free_inode(ntfs_vol_t *v, ntfs_inode_t *ni)
{
    uint64_t no = ni->mft_no;
    int r = na_free_all_clusters(ni);
    page_invalidate(v, no);
    ni_put(ni);
    int r2 = mft_free(v, no);
    return r ? r : r2;
}

/* ======================================================================= */
/* mount                                                                    */
/* ======================================================================= */
static int logfile_clean(ntfs_vol_t *v)
{
    int err = 0;
    ntfs_inode_t *ni = ni_get(v, 2, &err);
    if (!ni)
        return err;
    ntfs_attr_t na;
    int r = na_open(&na, ni, AT_DATA, NULL, 0);
    uint8_t *b = malloc(4096);
    int clean = 0;
    if (!r && b && na_pread(&na, 0, 4096, b) == 4096) {
        bool all_ff = true;
        for (int i = 0; i < 4096; i++)
            if (b[i] != 0xFF)
                all_ff = false;
        if (all_ff) {
            clean = 2; /* already empty */
        } else if (!memcmp(b, "RSTR", 4) || !memcmp(b, "CHKD", 4)) {
            uint32_t psz = rd32(b + 0x10);
            if (psz == 4096 && !fixup_remove(b, 4096, 512)) {
                uint16_t ra = rd16(b + 0x18);
                if (ra + 0x10 <= 4096) {
                    uint16_t in_use = rd16(b + ra + 0x0C), flags = rd16(b + ra + 0x0E);
                    clean = (in_use == 0xFFFF || (flags & 0x0002)) ? 1 : 0;
                }
            }
        }
    }
    free(b);
    na_close(&na);
    ni_put(ni);
    return r ? r : clean;
}

static int logfile_reset(ntfs_vol_t *v)
{
    int err = 0;
    ntfs_inode_t *ni = ni_get(v, 2, &err);
    if (!ni)
        return err;
    ntfs_attr_t na;
    int r = na_open(&na, ni, AT_DATA, NULL, 0);
    uint8_t *b = malloc(4096);
    if (!b)
        r = -ENOMEM;
    if (!r) {
        memset(b, 0xFF, 4096);
        for (uint64_t pos = 0; !r && pos < na.data_size; pos += 4096) {
            uint32_t n = (uint32_t)(na.data_size - pos < 4096 ? na.data_size - pos : 4096);
            r = na_write_raw(&na, pos, n, b);
        }
    }
    free(b);
    na_close(&na);
    ni_put(ni);
    return r;
}

static int hibernated(ntfs_vol_t *v)
{
    uint8_t name[24];
    int n = utf8_to_utf16("hiberfil.sys", 12, (uint16_t *)name, 12);
    int err = 0;
    ntfs_inode_t *root = ni_get(v, MFT_ROOT, &err);
    if (!root)
        return err;
    uint64_t mref;
    int r = lookup_child(root, (const uint16_t *)name, n, &mref, NULL);
    ni_put(root);
    if (r == -ENOENT)
        return 0;
    if (r)
        return r;
    ntfs_inode_t *ni = get_ref(v, mref, &err);
    if (!ni)
        return err;
    ntfs_attr_t na;
    uint8_t m[4] = { 0 };
    r = na_open(&na, ni, AT_DATA, NULL, 0);
    if (!r && na_pread(&na, 0, 4, m) != 4)
        memset(m, 0, 4);
    na_close(&na);
    ni_put(ni);
    return (!memcmp(m, "hibr", 4) || !memcmp(m, "HIBR", 4)) ? 1 : 0;
}

static int set_vol_flags(ntfs_vol_t *v, uint16_t set, uint16_t clear)
{
    int err = 0;
    ntfs_inode_t *ni = ni_get(v, 3, &err);
    if (!ni)
        return err;
    uint32_t vl = 0;
    uint8_t *vi = find_value(ni, AT_VOLUME_INFORMATION, &vl);
    int r = -EIO;
    if (vi && vl >= 12) {
        uint16_t f = (uint16_t)((rd16(vi + 10) | set) & ~clear);
        wr16(vi + 10, f);
        v->vol_flags = f;
        r = ni_write(ni);
    }
    ni_put(ni);
    return r;
}

/* Every change to the volume runs between change_begin() and change_end().
 * The dirty flag is on the card for exactly that time, so a volume that is
 * unplugged while nothing is being written stays clean. */
static int change_begin(ntfs_vol_t *v)
{
    if (v->ro)
        return -EROFS;
    if (v->dirty_set)
        return 0;
    int r = set_vol_flags(v, 0x0001, 0);
    if (!r)
        v->dirty_set = true;
    return r;
}

/* r is the result of the change. I/O and memory errors can stop an
 * operation half way; the flag then stays so chkdsk gets to look at it. */
static void change_end(ntfs_vol_t *v, int r)
{
    if (r == -EIO || r == -ENOMEM)
        v->keep_dirty = true;
    if (v->dirty_set && !v->keep_dirty && v->writers == 0 && !set_vol_flags(v, 0, 0x0001))
        v->dirty_set = false;
}

static void vol_free(ntfs_vol_t *v)
{
    na_close(&v->mftbmp);
    na_close(&v->clbmp);
    na_close(&v->upcase);
    rl_free(&v->mft_rl);
    ni_drop_all(v);
    for (int i = 0; i < NTFS_CACHE_PAGES; i++)
        free(v->pages[i].data);
    free(v->secbuf);
    free(v);
}

int ntfs_mount(const ntfs_blockdev_t *bd, bool read_only, ntfs_vol_t **out)
{
    if (!bd || !bd->read || bd->sector_size < 512 || bd->sector_size > 4096 || (bd->sector_size & (bd->sector_size - 1)))
        return -EINVAL;
    ntfs_vol_t *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    v->bd = *bd;
    v->sector_size = bd->sector_size;
    v->ro = true;
    v->secbuf = malloc(v->sector_size);
    for (int i = 0; i < NTFS_UPCASE_PAGES; i++)
        v->up[i].page = -1;
    int r = v->secbuf ? 0 : -ENOMEM;
    uint8_t *b = v->secbuf;
    if (!r)
        r = dev_read(v, 0, v->sector_size, b);
    if (!r && (memcmp(b + 3, "NTFS    ", 8) || b[510] != 0x55 || b[511] != 0xAA))
        r = -EINVAL;
    if (r) {
        vol_free(v);
        return r;
    }
    uint32_t bps = rd16(b + 0x0B), spc = b[0x0D];
    if (spc > 0x80)
        spc = 1u << (256 - spc);
    int8_t crec = (int8_t)b[0x40], cidx = (int8_t)b[0x44];
    v->spc = spc;
    v->cluster_size = bps * spc;
    v->nr_clusters = rd64(b + 0x28) / spc;
    v->mft_lcn = rd64(b + 0x30);
    v->mftmirr_lcn = rd64(b + 0x38);
    v->rec_size = crec > 0 ? (uint32_t)crec * v->cluster_size : 1u << -crec;
    v->idx_size = cidx > 0 ? (uint32_t)cidx * v->cluster_size : 1u << -cidx;
    if (bps != v->sector_size || !spc || (spc & (spc - 1)) || v->cluster_size > 2u * 1024 * 1024 ||
        (v->rec_size != 1024 && v->rec_size != 2048 && v->rec_size != 4096) ||
        v->idx_size != NTFS_PAGE_SIZE || v->nr_clusters == 0 || v->mft_lcn >= v->nr_clusters ||
        v->nr_clusters > (uint64_t)v->bd.sector_count / spc + 1) {
        vol_free(v);
        return -EINVAL;
    }
    v->idx_vcn_size = v->cluster_size <= v->idx_size ? v->cluster_size : 512;

    /* bootstrap: enough of $MFT to read its own record */
    rl_push(&v->mft_rl, 0, (int64_t)v->mft_lcn, (int64_t)((16 * v->rec_size + v->cluster_size - 1) / v->cluster_size));
    v->mft_ni = ni_get(v, 0, &r);
    if (!v->mft_ni) {
        vol_free(v);
        return r;
    }
    v->mft_ni->pinned = true;
    {
        ntfs_actx_t c;
        r = actx_find(v->mft_ni, AT_DATA, NULL, 0, 0, &c);
        ntfs_rl_t rl = { 0 };
        uint64_t dsize = 0, alloc = 0;
        int64_t hv = -1;
        if (!r) {
            uint8_t *a = actx_attr(&c);
            dsize = rd64(a + AN_DSIZE);
            alloc = rd64(a + AN_ALLOC);
            hv = (int64_t)rd64(a + AN_HVCN);
            r = a[AH_NONRES] ? rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, &rl) : -EIO;
            actx_put(&c);
        }
        if (!r) {
            rl_free(&v->mft_rl);
            v->mft_rl = rl;
            int64_t total = (int64_t)(alloc / v->cluster_size);
            while (!r && hv + 1 < total) {
                r = actx_find(v->mft_ni, AT_DATA, NULL, 0, hv + 1, &c);
                if (r)
                    break;
                uint8_t *a = actx_attr(&c);
                int64_t lv = (int64_t)rd64(a + AN_LVCN);
                int64_t nh = (int64_t)rd64(a + AN_HVCN);
                if (lv != hv + 1 || nh < lv)
                    r = -EIO;
                else
                    r = rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), lv, &v->mft_rl);
                hv = nh;
                actx_put(&c);
            }
        }
        v->mft_records = dsize / v->rec_size;
    }
    if (!r)
        r = na_open(&v->mftbmp, v->mft_ni, AT_BITMAP, NULL, 0);
    /* $MFTMirr size */
    if (!r) {
        ntfs_inode_t *mm = ni_get(v, 1, &r);
        if (mm) {
            ntfs_attr_t na;
            if (!na_open(&na, mm, AT_DATA, NULL, 0)) {
                v->mftmirr_recs = (uint32_t)(na.data_size / v->rec_size);
                na_close(&na);
            }
            ni_put(mm);
        }
    }
    /* $Volume */
    if (!r) {
        ntfs_inode_t *vn = ni_get(v, 3, &r);
        if (vn) {
            uint32_t vl = 0;
            uint8_t *vi = find_value(vn, AT_VOLUME_INFORMATION, &vl);
            if (vi && vl >= 12) {
                v->major = vi[8];
                v->minor = vi[9];
                v->vol_flags = rd16(vi + 10);
            } else {
                r = -EIO;
            }
            ni_put(vn);
        }
    }
    if (!r) {
        v->bitmap_ni = ni_get(v, 6, &r);
        if (v->bitmap_ni) {
            v->bitmap_ni->pinned = true;
            r = na_open(&v->clbmp, v->bitmap_ni, AT_DATA, NULL, 0);
        }
    }
    if (!r) {
        v->upcase_ni = ni_get(v, 10, &r);
        if (v->upcase_ni) {
            v->upcase_ni->pinned = true;
            r = na_open(&v->upcase, v->upcase_ni, AT_DATA, NULL, 0);
            v->upcase_len = (uint32_t)(v->upcase.data_size / 2);
        }
    }
    if (!r && v->clbmp.data_size * 8 < v->nr_clusters)
        r = -EIO;
    if (!r)
        r = cl_count_free(v);
    if (r) {
        vol_free(v);
        return r;
    }
    v->alloc_hint = (int64_t)(v->mft_lcn + v->nr_clusters / 8);
    if ((uint64_t)v->alloc_hint >= v->nr_clusters)
        v->alloc_hint = 0;
    v->mft_hint = NTFS_FIRST_USER_MFT;

    v->ro_reason = NTFS_RO_REQUESTED;
    if (!read_only && v->bd.write) {
        int lc = 0;
        if (!(v->major > 3 || (v->major == 3 && v->minor >= 1)))
            v->ro_reason = NTFS_RO_VERSION;
        else if ((lc = logfile_clean(v)) <= 0)
            v->ro_reason = NTFS_RO_LOGFILE;
        else if (hibernated(v) != 0)
            v->ro_reason = NTFS_RO_HIBERNATED;
        else {
            v->ro = false;
            v->ro_reason = NTFS_RO_NONE;
            if (v->vol_flags & 0x0001) {
                /* Found dirty (interrupted write, or Windows asked for a
                 * check): still writable, but the flag is not ours to
                 * clear. It stays until chkdsk has looked at the volume. */
                v->dirty_set = true;
                v->keep_dirty = true;
                v->was_dirty = true;
            }
            r = (lc == 2) ? 0 : logfile_reset(v);
            if (r) {
                vol_free(v);
                return r;
            }
        }
    }
    *out = v;
    return 0;
}

bool ntfs_is_read_only(const ntfs_vol_t *v)
{
    return v->ro;
}

ntfs_ro_reason_t ntfs_ro_reason(const ntfs_vol_t *v)
{
    return (ntfs_ro_reason_t)v->ro_reason;
}

bool ntfs_was_dirty(const ntfs_vol_t *v)
{
    return v->was_dirty;
}

int ntfs_umount(ntfs_vol_t *v)
{
    if (!v)
        return -EINVAL;
    int r = 0;
    if (!v->ro && v->dirty_set && !v->keep_dirty)
        r = set_vol_flags(v, 0, 0x0001);
    vol_free(v);
    return r;
}

int ntfs_statfs(ntfs_vol_t *v, uint64_t *total, uint64_t *free_b)
{
    if (total)
        *total = v->nr_clusters * v->cluster_size;
    if (free_b)
        *free_b = v->free_clusters * v->cluster_size;
    return 0;
}

/* ======================================================================= */
/* stat / directories                                                       */
/* ======================================================================= */
int ntfs_stat(ntfs_vol_t *v, const char *path, ntfs_stat_t *st)
{
    ntfs_inode_t *ni;
    int r = resolve(v, path, &ni);
    if (r)
        return r;
    r = fill_stat(v, ni, st);
    ni_put(ni);
    return r;
}

int ntfs_opendir(ntfs_vol_t *v, const char *path, ntfs_dir_t **out)
{
    ntfs_inode_t *ni;
    int r = resolve(v, path, &ni);
    if (r)
        return r;
    if (!ni_is_dir(ni)) {
        ni_put(ni);
        return -ENOTDIR;
    }
    if (ni_fattr(ni) & FA_REPARSE) {
        ni_put(ni);
        return -ENOTSUP;
    }
    ntfs_dir_t *d = calloc(1, sizeof(*d));
    if (!d) {
        ni_put(ni);
        return -ENOMEM;
    }
    d->vol = v;
    d->ni = ni;
    *out = d;
    return 0;
}

int ntfs_readdir(ntfs_dir_t *d, char *name, size_t name_len, ntfs_stat_t *st)
{
    uint8_t *fn = d->fn;
    for (;;) {
        ntfs_index_t ix;
        int r = idx_open(&ix, d->ni);
        if (r)
            return r;
        uint64_t mref;
        r = idx_next(&ix, d->started ? d->last : NULL, &mref, fn);
        idx_close(&ix);
        if (r <= 0)
            return r;
        memcpy(d->last, fn, fn_len(fn));
        d->started = true;
        if (fn[FN_NTYPE] == FN_DOS)
            continue;
        if (MREF_NO(mref) < 16 && d->ni->mft_no == MFT_ROOT)
            continue;
        if (MREF_NO(mref) == d->ni->mft_no)
            continue;
        r = utf16_to_utf8((const uint16_t *)(fn + FN_NAME), fn[FN_NLEN], name, name_len);
        if (r < 0)
            return r;
        if (st) {
            memset(st, 0, sizeof(*st));
            st->inode = MREF_NO(mref);
            uint32_t fa = rd32(fn + FN_FATTR);
            st->is_dir = (fa & FA_DUP_DIR) != 0;
            st->size = st->is_dir ? 0 : rd64(fn + FN_DSIZE);
            st->read_only = d->vol->ro || (fa & FA_READONLY);
            st->ctime = ntfs_to_unix((int64_t)rd64(fn + FN_CTIME));
            st->mtime = ntfs_to_unix((int64_t)rd64(fn + FN_MTIME));
            st->atime = ntfs_to_unix((int64_t)rd64(fn + FN_ATIME));
        }
        return 1;
    }
}

int ntfs_closedir(ntfs_dir_t *d)
{
    if (!d)
        return -EINVAL;
    ni_put(d->ni);
    free(d);
    return 0;
}

static int mkdir_impl(ntfs_vol_t *v, const char *path)
{
    ntfs_inode_t *p;
    uint8_t name[2 * NTFS_MAX_NAME];
    int nlen;
    int r = resolve_parent(v, path, &p, name, &nlen);
    if (r)
        return r;
    if (nlen == 0) {
        ni_put(p);
        return -EEXIST;
    }
    uint64_t mref;
    r = lookup_child(p, (const uint16_t *)name, nlen, &mref, NULL);
    if (r == 0)
        r = -EEXIST;
    else if (r == -ENOENT) {
        ntfs_inode_t *ni;
        r = create_inode(v, p, name, nlen, true, &ni);
        if (!r)
            ni_put(ni);
    }
    if (!r) {
        si_touch(p, true);
        ni_write(p);
    }
    ni_put(p);
    return r;
}

int ntfs_mkdir(ntfs_vol_t *v, const char *path)
{
    int r = change_begin(v);
    if (r)
        return r;
    r = mkdir_impl(v, path);
    change_end(v, r);
    return r;
}

/* Common part of unlink/rmdir. */
static int remove_path_impl(ntfs_vol_t *v, const char *path, bool want_dir, uint8_t *scratch)
{
    if (v->ro)
        return -EROFS;
    ntfs_inode_t *p;
    uint8_t *name = scratch;
    int nlen;
    int r = resolve_parent(v, path, &p, name, &nlen);
    if (r)
        return r;
    if (nlen == 0) {
        ni_put(p);
        return -EBUSY;
    }
    uint64_t mref;
    uint8_t *fn = scratch + 2 * NTFS_MAX_NAME;
    r = lookup_child(p, (const uint16_t *)name, nlen, &mref, fn);
    ntfs_inode_t *ni = NULL;
    if (!r)
        ni = get_ref(v, mref, &r);
    if (!r) {
        bool dir = ni_is_dir(ni);
        if (ni->mft_no < 16)
            r = -EACCES;
        else if (want_dir && !dir)
            r = -ENOTDIR;
        else if (!want_dir && dir)
            r = -EISDIR;
        else if (ni->refs > 1)
            r = -EBUSY;
        else if (dir) {
            ntfs_index_t ix;
            r = idx_open(&ix, ni);
            if (!r) {
                int e = idx_is_empty(&ix);
                idx_close(&ix);
                r = e < 0 ? e : (e ? 0 : -ENOTEMPTY);
            }
        }
    }
    if (!r) {
        bool last = false;
        r = remove_name(v, p, ni, fn, &last);
        if (!r) {
            if (last) {
                r = free_inode(v, ni);
                ni = NULL;
            } else {
                si_touch(ni, false);
                r = ni_write(ni);
            }
        }
        si_touch(p, true);
        ni_write(p);
    }
    if (ni)
        ni_put(ni);
    ni_put(p);
    return r;
}

static int remove_path(ntfs_vol_t *v, const char *path, bool want_dir)
{
    uint8_t *scratch = malloc(2 * NTFS_MAX_NAME + NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = change_begin(v);
    if (!r_) {
        r_ = remove_path_impl(v, path, want_dir, scratch);
        change_end(v, r_);
    }
    free(scratch);
    return r_;
}

int ntfs_unlink(ntfs_vol_t *v, const char *path)
{
    return remove_path(v, path, false);
}

int ntfs_rmdir(ntfs_vol_t *v, const char *path)
{
    return remove_path(v, path, true);
}

/* Is `dir` the inode `anc` or below it? */
static int is_below(ntfs_vol_t *v, ntfs_inode_t *dir, uint64_t anc)
{
    uint64_t cur = dir->mft_no;
    for (int guard = 0; guard < 256; guard++) {
        if (cur == anc)
            return 1;
        if (cur == MFT_ROOT)
            return 0;
        int err = 0;
        ntfs_inode_t *ni = ni_get(v, cur, &err);
        if (!ni)
            return err;
        uint32_t off = rec_find(ni->rec, AT_FILE_NAME, NULL, 0, -1, 0);
        uint64_t parent = off ? MREF_NO(rd64(rv_value(ni->rec + off) + FN_PARENT)) : MFT_ROOT;
        ni_put(ni);
        cur = parent;
    }
    return -EIO;
}

static int ntfs_rename_impl(ntfs_vol_t *v, const char *from, const char *to, uint8_t *scratch)
{
    if (v->ro)
        return -EROFS;
    ntfs_inode_t *p1 = NULL, *p2 = NULL, *src = NULL;
    uint8_t *n1 = scratch, *n2 = scratch + 2 * NTFS_MAX_NAME, *fn1 = scratch + 4 * NTFS_MAX_NAME;
    int l1, l2;
    uint64_t mref1, mref2;
    int r = resolve_parent(v, from, &p1, n1, &l1);
    if (r)
        return r;
    if (l1 == 0) {
        r = -EBUSY;
        goto out;
    }
    r = lookup_child(p1, (const uint16_t *)n1, l1, &mref1, fn1);
    if (!r)
        src = get_ref(v, mref1, &r);
    if (r)
        goto out;
    if (src->mft_no < 16) {
        r = -EACCES;
        goto out;
    }
    r = resolve_parent(v, to, &p2, n2, &l2);
    if (r)
        goto out;
    if (l2 == 0 || (r = name_check(n2, l2)))
        goto out_inval;
    bool sdir = ni_is_dir(src);
    if (sdir) {
        int b = is_below(v, p2, src->mft_no);
        if (b) {
            r = b < 0 ? b : -EINVAL;
            goto out;
        }
    }
    r = lookup_child(p2, (const uint16_t *)n2, l2, &mref2, NULL);
    if (r == 0) {
        if (MREF_NO(mref2) == src->mft_no) {
            if (p1 == p2 && l1 == l2 && !memcmp(n1, n2, 2u * l1)) {
                r = 0;
                goto out;
            }
        } else {
            int err = 0;
            ntfs_inode_t *t = get_ref(v, mref2, &err);
            if (!t) {
                r = err;
                goto out;
            }
            bool tdir = ni_is_dir(t);
            ni_put(t);
            if (tdir && !sdir) {
                r = -EISDIR;
                goto out;
            }
            if (!tdir && sdir) {
                r = -ENOTDIR;
                goto out;
            }
            /* remove the target by name in p2 */
            uint8_t *tfn = scratch + 4 * NTFS_MAX_NAME + NTFS_FN_MAX;
            r = lookup_child(p2, (const uint16_t *)n2, l2, &mref2, tfn);
            if (!r) {
                t = get_ref(v, mref2, &err);
                if (!t) {
                    r = err;
                    goto out;
                }
                if (t->refs > 1)
                    r = -EBUSY;
                if (!r && tdir) {
                    ntfs_index_t ix;
                    r = idx_open(&ix, t);
                    if (!r) {
                        int e = idx_is_empty(&ix);
                        idx_close(&ix);
                        r = e < 0 ? e : (e ? 0 : -ENOTEMPTY);
                    }
                }
                bool last = false;
                if (!r)
                    r = remove_name(v, p2, t, tfn, &last);
                if (!r && last) {
                    r = free_inode(v, t);
                    t = NULL;
                } else if (!r) {
                    r = ni_write(t);
                }
                if (t)
                    ni_put(t);
            }
            if (r)
                goto out;
        }
    } else if (r != -ENOENT) {
        goto out;
    }
    /* drop the old name, add the new one */
    uint8_t *fn = scratch + 4 * NTFS_MAX_NAME + 2 * NTFS_FN_MAX;
    uint8_t *si = find_value(src, AT_STANDARD_INFORMATION, NULL);
    uint32_t fl = build_fn(fn, p2, n2, l2, name_space(n2, l2), si, sdir);
    r = make_room(src, ALIGN8(0x18 + fl), name_attr_bytes(src, fn1));
    if (r)
        goto out;
    si = find_value(src, AT_STANDARD_INFORMATION, NULL);
    if (si)
        memcpy(fn + FN_CTIME, si + SI_CTIME, 32);
    bool last = false;
    r = remove_name(v, p1, src, fn1, &last);
    if (r)
        goto out;
    r = add_fn_attr(src->rec, fn, fl);
    bool added = !r;
    if (!r) {
        wr16(src->rec + MR_LINKS, (uint16_t)(rd16(src->rec + MR_LINKS) + 1));
        si_touch(src, false);
        r = ni_write(src);
    }
    if (!r) {
        ntfs_index_t ix;
        r = idx_open(&ix, p2);
        if (!r) {
            r = idx_insert(&ix, fn, fl, ni_mref(src));
            idx_close(&ix);
        }
    }
    if (r) {
        /* roll back to the old name */
        if (added) {
            uint32_t off = rec_find(src->rec, AT_FILE_NAME, NULL, 0, -1, 0);
            for (; off; off = rec_find(src->rec, AT_FILE_NAME, NULL, 0, -1, off))
                if (!memcmp(rv_value(src->rec + off), fn, fl))
                    break;
            if (off) {
                rec_remove_attr(src->rec, off);
                wr16(src->rec + MR_LINKS, (uint16_t)(rd16(src->rec + MR_LINKS) - 1));
            }
        }
        uint32_t ol = fn_len(fn1);
        if (!add_fn_attr(src->rec, fn1, ol)) {
            wr16(src->rec + MR_LINKS, (uint16_t)(rd16(src->rec + MR_LINKS) + 1));
            ni_write(src);
            ntfs_index_t ix;
            if (!idx_open(&ix, p1)) {
                idx_insert(&ix, fn1, ol, ni_mref(src));
                idx_close(&ix);
            }
        }
        goto out;
    }
    r = sync_names(v, src);
    si_touch(p1, true);
    ni_write(p1);
    if (p2 != p1) {
        si_touch(p2, true);
        ni_write(p2);
    }
    goto out;
out_inval:
    if (!r)
        r = -EINVAL;
out:
    if (src)
        ni_put(src);
    if (p2)
        ni_put(p2);
    if (p1)
        ni_put(p1);
    return r;
}

int ntfs_rename(ntfs_vol_t *v, const char *from, const char *to)
{
    uint8_t *scratch = malloc(4 * NTFS_MAX_NAME + 3 * NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = change_begin(v);
    if (!r_) {
        r_ = ntfs_rename_impl(v, from, to, scratch);
        change_end(v, r_);
    }
    free(scratch);
    return r_;
}

int ntfs_utime(ntfs_vol_t *v, const char *path, int64_t atime, int64_t mtime)
{
    ntfs_inode_t *ni;
    int r = change_begin(v);
    if (r)
        return r;
    r = resolve(v, path, &ni);
    if (r) {
        change_end(v, r);
        return r;
    }
    uint8_t *si = find_value(ni, AT_STANDARD_INFORMATION, NULL);
    if (si) {
        wr64(si + SI_ATIME, (uint64_t)ntfs_from_unix(atime));
        wr64(si + SI_MTIME, (uint64_t)ntfs_from_unix(mtime));
        wr64(si + SI_CHTIME, (uint64_t)ntfs_now());
        r = sync_names(v, ni);
    } else {
        r = -EIO;
    }
    ni_put(ni);
    change_end(v, r);
    return r;
}

/* ======================================================================= */
/* files                                                                    */
/* ======================================================================= */
static int open_impl(ntfs_vol_t *v, const char *path, int flags, ntfs_file_t **out)
{
    int acc = flags & O_ACCMODE;
    bool wr = acc != O_RDONLY;
    ntfs_inode_t *p;
    uint8_t name[2 * NTFS_MAX_NAME];
    int nlen;
    int r = resolve_parent(v, path, &p, name, &nlen);
    if (r)
        return r;
    if (nlen == 0) {
        ni_put(p);
        return -EISDIR;
    }
    uint64_t mref;
    ntfs_inode_t *ni = NULL;
    bool created = false;
    r = lookup_child(p, (const uint16_t *)name, nlen, &mref, NULL);
    if (r == 0) {
        if ((flags & O_CREAT) && (flags & O_EXCL))
            r = -EEXIST;
        else
            ni = get_ref(v, mref, &r);
    } else if (r == -ENOENT && (flags & O_CREAT)) {
        r = create_inode(v, p, name, nlen, false, &ni);
        created = !r;
        if (!r) {
            si_touch(p, true);
            ni_write(p);
        }
    }
    ni_put(p);
    if (r)
        return r;
    if (ni_is_dir(ni)) {
        ni_put(ni);
        return -EISDIR;
    }
    uint32_t fa = ni_fattr(ni);
    if (fa & FA_REPARSE) {
        ni_put(ni);
        return -ENOTSUP;
    }
    if (wr && (fa & FA_READONLY) && !created) {
        ni_put(ni);
        return -EACCES;
    }
    if (wr && ni->mft_no < 16) {
        ni_put(ni);
        return -EACCES;
    }
    ntfs_file_t *f = calloc(1, sizeof(*f));
    if (!f) {
        ni_put(ni);
        return -ENOMEM;
    }
    f->vol = v;
    f->ni = ni;
    f->flags = flags;
    r = na_open(&f->na, ni, AT_DATA, NULL, 0);
    if (!r && wr && (f->na.flags & (AF_COMPRESSED | AF_ENCRYPTED)))
        r = -ENOTSUP;
    if (!r && wr && (flags & O_TRUNC) && f->na.data_size) {
        r = na_truncate(&f->na, 0);
        f->modified = true;
    }
    if (r) {
        na_close(&f->na);
        ni_put(ni);
        free(f);
        return r;
    }
    if (created)
        f->modified = true;
    v->open_files++;
    *out = f;
    return 0;
}

int ntfs_open(ntfs_vol_t *v, const char *path, int flags, ntfs_file_t **out)
{
    bool wr = (flags & O_ACCMODE) != O_RDONLY;
    if (!wr && !(flags & (O_CREAT | O_TRUNC)))
        return open_impl(v, path, flags, out);
    int r = change_begin(v);
    if (r)
        return r;
    r = open_impl(v, path, flags, out);
    if (!r && wr)
        v->writers++; /* the flag stays until this file is closed */
    else
        change_end(v, r);
    return r;
}

int64_t ntfs_read(ntfs_file_t *f, void *buf, size_t n)
{
    if ((f->flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;
    int64_t r = na_pread(&f->na, f->pos, n, buf);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

int64_t ntfs_write(ntfs_file_t *f, const void *buf, size_t n)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    if (f->flags & O_APPEND) {
        int r = na_refresh(&f->na);
        if (r)
            return r;
        f->pos = f->na.data_size;
    }
    int64_t r = na_pwrite(&f->na, f->pos, n, buf);
    if (r > 0) {
        f->pos += (uint64_t)r;
        f->modified = true;
    }
    if (r == -EIO || r == -ENOMEM)
        f->vol->keep_dirty = true;
    return r;
}

int64_t ntfs_seek(ntfs_file_t *f, int64_t off, int whence)
{
    int64_t base;
    if (whence == 0)
        base = 0;
    else if (whence == 1)
        base = (int64_t)f->pos;
    else if (whence == 2) {
        int r = na_refresh(&f->na);
        if (r)
            return r;
        base = (int64_t)f->na.data_size;
    } else
        return -EINVAL;
    if (base + off < 0)
        return -EINVAL;
    f->pos = (uint64_t)(base + off);
    return (int64_t)f->pos;
}

int ntfs_ftruncate(ntfs_file_t *f, uint64_t len)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    int r = na_truncate(&f->na, len);
    if (!r)
        f->modified = true;
    if (r == -EIO || r == -ENOMEM)
        f->vol->keep_dirty = true;
    return r;
}

int ntfs_fstat(ntfs_file_t *f, ntfs_stat_t *st)
{
    return fill_stat(f->vol, f->ni, st);
}

int ntfs_fsync(ntfs_file_t *f)
{
    if (!f->modified)
        return 0;
    int r0 = na_trim(&f->na);
    if (r0)
        return r0;
    si_touch(f->ni, true);
    int r = sync_names(f->vol, f->ni);
    if (!r)
        f->modified = false;
    return r;
}

int ntfs_close(ntfs_file_t *f)
{
    if (!f)
        return -EINVAL;
    ntfs_vol_t *v = f->vol;
    bool wr = (f->flags & O_ACCMODE) != O_RDONLY;
    int r = ntfs_fsync(f);
    na_close(&f->na);
    ni_put(f->ni);
    v->open_files--;
    free(f);
    if (wr) {
        v->writers--;
        change_end(v, r);
    }
    return r;
}
