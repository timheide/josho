/* NTFS core: device access, fixups, runlists, MFT records, attributes,
 * cluster/MFT allocation, metadata caches, name collation. */
#include "ntfs_int.h"

#include <time.h>

/* ======================================================================= */
/* time                                                                     */
/* ======================================================================= */
#define NTFS_EPOCH_DELTA 11644473600LL

int64_t ntfs_from_unix(int64_t t) { return (t + NTFS_EPOCH_DELTA) * 10000000LL; }
int64_t ntfs_to_unix(int64_t t) { return t / 10000000LL - NTFS_EPOCH_DELTA; }
int64_t ntfs_now(void) { return ntfs_from_unix((int64_t)time(NULL)); }

/* ======================================================================= */
/* device                                                                   */
/* ======================================================================= */
int dev_read(ntfs_vol_t *v, uint64_t off, uint32_t len, void *buf)
{
    uint32_t ss = v->sector_size;
    if ((off % ss) || (len % ss))
        return -EINVAL;
    if ((off + len) / ss > v->bd.sector_count)
        return -EIO;
    return v->bd.read(v->bd.ctx, off / ss, len / ss, buf) ? -EIO : 0;
}

int dev_write(ntfs_vol_t *v, uint64_t off, uint32_t len, const void *buf)
{
    uint32_t ss = v->sector_size;
    if (v->ro)
        return -EROFS;
    if ((off % ss) || (len % ss))
        return -EINVAL;
    if ((off + len) / ss > v->bd.sector_count)
        return -EIO;
    return v->bd.write(v->bd.ctx, off / ss, len / ss, buf) ? -EIO : 0;
}

/* Byte granular access through the sector scratch buffer. */
static int dev_rw_bytes(ntfs_vol_t *v, uint64_t off, uint32_t len, void *buf, bool wr)
{
    uint8_t *p = buf;
    uint32_t ss = v->sector_size;
    int r;
    while (len) {
        uint32_t in = (uint32_t)(off % ss);
        if (in == 0 && len >= ss) {
            uint32_t n = len - len % ss;
            r = wr ? dev_write(v, off, n, p) : dev_read(v, off, n, p);
            if (r)
                return r;
            off += n; p += n; len -= n;
            continue;
        }
        uint32_t n = ss - in;
        if (n > len)
            n = len;
        r = dev_read(v, off - in, ss, v->secbuf);
        if (r)
            return r;
        if (wr) {
            memcpy(v->secbuf + in, p, n);
            r = dev_write(v, off - in, ss, v->secbuf);
            if (r)
                return r;
        } else {
            memcpy(p, v->secbuf + in, n);
        }
        off += n; p += n; len -= n;
    }
    return 0;
}

/* ======================================================================= */
/* fixups (update sequence array, 512 byte stride)                          */
/* ======================================================================= */
int fixup_remove(uint8_t *b, uint32_t size, uint32_t sector)
{
    (void)sector;
    uint16_t uofs = rd16(b + 4), ucnt = rd16(b + 6);
    if (ucnt != size / 512 + 1 || (uofs & 1) || uofs + 2u * ucnt > size)
        return -EIO;
    uint16_t usn = rd16(b + uofs);
    for (uint32_t i = 1; i < ucnt; i++) {
        uint8_t *p = b + i * 512 - 2;
        if (rd16(p) != usn)
            return -EIO;
        wr16(p, rd16(b + uofs + 2 * i));
    }
    return 0;
}

void fixup_apply(uint8_t *b, uint32_t size, uint32_t sector)
{
    (void)sector;
    uint16_t uofs = rd16(b + 4), ucnt = rd16(b + 6);
    (void)size;
    uint16_t usn = (uint16_t)(rd16(b + uofs) + 1);
    if (usn == 0 || usn == 0xFFFF)
        usn = 1;
    wr16(b + uofs, usn);
    for (uint32_t i = 1; i < ucnt; i++) {
        uint8_t *p = b + i * 512 - 2;
        wr16(b + uofs + 2 * i, rd16(p));
        wr16(p, usn);
    }
}

/* ======================================================================= */
/* runlists                                                                 */
/* ======================================================================= */
void rl_free(ntfs_rl_t *rl)
{
    free(rl->r);
    rl->r = NULL;
    rl->n = rl->cap = 0;
}

int rl_push(ntfs_rl_t *rl, int64_t vcn, int64_t lcn, int64_t len)
{
    if (len <= 0)
        return 0;
    if (rl->n) {
        ntfs_run_t *l = &rl->r[rl->n - 1];
        if (l->vcn + l->len == vcn &&
            ((l->lcn < 0 && lcn < 0) || (l->lcn >= 0 && lcn >= 0 && l->lcn + l->len == lcn))) {
            l->len += len;
            return 0;
        }
    }
    if (rl->n == rl->cap) {
        size_t nc = rl->cap ? rl->cap * 2 : 8;
        ntfs_run_t *n = realloc(rl->r, nc * sizeof(*n));
        if (!n)
            return -ENOMEM;
        rl->r = n;
        rl->cap = nc;
    }
    rl->r[rl->n++] = (ntfs_run_t){ vcn, lcn < 0 ? -1 : lcn, len };
    return 0;
}

static int64_t rd_signed(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++)
        v |= (uint64_t)p[i] << (8 * i);
    if (n < 8 && (p[n - 1] & 0x80))
        v |= ~0ull << (8 * n);
    return (int64_t)v;
}

int rl_decode(const uint8_t *mp, uint32_t maxlen, int64_t vcn, ntfs_rl_t *rl)
{
    const uint8_t *p = mp, *end = mp + maxlen;
    int64_t lcn = 0;
    while (p < end && *p) {
        int lb = *p & 0xF, ob = *p >> 4;
        p++;
        if (lb == 0 || lb > 8 || ob > 8 || p + lb + ob > end)
            return -EIO;
        int64_t len = rd_signed(p, lb);
        p += lb;
        if (len <= 0)
            return -EIO;
        int r;
        if (ob) {
            lcn += rd_signed(p, ob);
            p += ob;
            if (lcn < 0)
                return -EIO;
            r = rl_push(rl, vcn, lcn, len);
        } else {
            r = rl_push(rl, vcn, -1, len);
        }
        if (r)
            return r;
        vcn += len;
    }
    return 0;
}

static int signed_bytes(int64_t v)
{
    int n = 1;
    while (n < 8) {
        int64_t lim = (int64_t)1 << (8 * n - 1);
        if (v >= -lim && v < lim)
            break;
        n++;
    }
    return n;
}

uint32_t rl_encoded_size(const ntfs_rl_t *rl, size_t from)
{
    uint32_t sz = 1;
    int64_t prev = 0;
    for (size_t i = from; i < rl->n; i++) {
        sz += 1 + (uint32_t)signed_bytes(rl->r[i].len);
        if (rl->r[i].lcn >= 0) {
            sz += (uint32_t)signed_bytes(rl->r[i].lcn - prev);
            prev = rl->r[i].lcn;
        }
    }
    return sz;
}

int rl_encode(const ntfs_rl_t *rl, size_t from, uint8_t *dst, uint32_t dstlen)
{
    uint8_t *p = dst, *end = dst + dstlen;
    int64_t prev = 0;
    for (size_t i = from; i < rl->n; i++) {
        int lb = signed_bytes(rl->r[i].len), ob = 0;
        int64_t d = 0;
        if (rl->r[i].lcn >= 0) {
            d = rl->r[i].lcn - prev;
            ob = signed_bytes(d);
            prev = rl->r[i].lcn;
        }
        if (p + 1 + lb + ob >= end)
            return -ENOSPC;
        *p++ = (uint8_t)(lb | (ob << 4));
        for (int k = 0; k < lb; k++)
            *p++ = (uint8_t)((uint64_t)rl->r[i].len >> (8 * k));
        for (int k = 0; k < ob; k++)
            *p++ = (uint8_t)((uint64_t)d >> (8 * k));
    }
    *p++ = 0;
    while (p < end)
        *p++ = 0;
    return 0;
}

int64_t rl_vcn_end(const ntfs_rl_t *rl)
{
    return rl->n ? rl->r[rl->n - 1].vcn + rl->r[rl->n - 1].len : 0;
}

int rl_map(const ntfs_rl_t *rl, int64_t vcn, int64_t *lcn, int64_t *count)
{
    size_t lo = 0, hi = rl->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const ntfs_run_t *r = &rl->r[mid];
        if (vcn < r->vcn)
            hi = mid;
        else if (vcn >= r->vcn + r->len)
            lo = mid + 1;
        else {
            *lcn = r->lcn < 0 ? -1 : r->lcn + (vcn - r->vcn);
            *count = r->len - (vcn - r->vcn);
            return 0;
        }
    }
    return -ENOENT;
}

/* ======================================================================= */
/* MFT records                                                              */
/* ======================================================================= */
static int mft_io(ntfs_vol_t *v, uint64_t no, uint8_t *buf, bool wr)
{
    uint64_t off = no * v->rec_size;
    uint32_t done = 0;
    while (done < v->rec_size) {
        uint64_t pos = off + done;
        int64_t lcn, cnt;
        if (rl_map(&v->mft_rl, (int64_t)(pos / v->cluster_size), &lcn, &cnt) || lcn < 0)
            return -EIO;
        uint32_t in = (uint32_t)(pos % v->cluster_size);
        uint64_t avail = (uint64_t)cnt * v->cluster_size - in;
        uint32_t n = v->rec_size - done;
        if (n > avail)
            n = (uint32_t)avail;
        uint64_t doff = (uint64_t)lcn * v->cluster_size + in;
        int r = wr ? dev_rw_bytes(v, doff, n, buf + done, true) : dev_rw_bytes(v, doff, n, buf + done, false);
        if (r)
            return r;
        done += n;
    }
    return 0;
}

int mft_read(ntfs_vol_t *v, uint64_t no, uint8_t *buf)
{
    int r = mft_io(v, no, buf, false);
    if (r)
        return r;
    if (memcmp(buf, "FILE", 4) != 0)
        return -EIO;
    if (fixup_remove(buf, v->rec_size, 512))
        return -EIO;
    if (rd16(buf + MR_ATTR_OFS) >= v->rec_size || rd32(buf + MR_USED) > v->rec_size)
        return -EIO;
    return 0;
}

int mft_write(ntfs_vol_t *v, uint64_t no, uint8_t *buf)
{
    if (v->ro)
        return -EROFS;
    if (rd16(buf + MR_USA_OFS) >= 0x30)
        wr32(buf + MR_RECNO, (uint32_t)no);
    fixup_apply(buf, v->rec_size, 512);
    int r = mft_io(v, no, buf, true);
    if (!r && no < v->mftmirr_recs)
        r = dev_rw_bytes(v, v->mftmirr_lcn * v->cluster_size + no * v->rec_size, v->rec_size, buf, true);
    fixup_remove(buf, v->rec_size, 512);
    return r;
}

/* ======================================================================= */
/* inode cache                                                              */
/* ======================================================================= */
ntfs_inode_t *ni_find_loaded(ntfs_vol_t *v, uint64_t no)
{
    for (ntfs_inode_t *n = v->inodes; n; n = n->next)
        if (n->mft_no == no)
            return n;
    return NULL;
}

static void ni_evict(ntfs_vol_t *v)
{
    for (;;) {
        int unused = 0;
        ntfs_inode_t *victim = NULL;
        for (ntfs_inode_t *n = v->inodes; n; n = n->next) {
            if (n->refs || n->pinned)
                continue;
            unused++;
            if (!victim || n->tick < victim->tick)
                victim = n;
        }
        if (unused <= NTFS_INODE_KEEP || !victim)
            return;
        ntfs_inode_t **pp = &v->inodes;
        while (*pp != victim)
            pp = &(*pp)->next;
        *pp = victim->next;
        free(victim->rec);
        free(victim);
    }
}

ntfs_inode_t *ni_get(ntfs_vol_t *v, uint64_t no, int *err)
{
    ntfs_inode_t *n = ni_find_loaded(v, no);
    if (n) {
        n->refs++;
        n->tick = ++v->tick;
        return n;
    }
    n = calloc(1, sizeof(*n));
    uint8_t *rec = malloc(v->rec_size);
    if (!n || !rec) {
        free(n);
        free(rec);
        *err = -ENOMEM;
        return NULL;
    }
    int r = mft_read(v, no, rec);
    if (r) {
        free(n);
        free(rec);
        *err = r;
        return NULL;
    }
    n->vol = v;
    n->mft_no = no;
    n->rec = rec;
    n->refs = 1;
    n->gen = 1;
    n->tick = ++v->tick;
    n->next = v->inodes;
    v->inodes = n;
    ni_evict(v);
    return n;
}

void ni_put(ntfs_inode_t *ni)
{
    if (!ni)
        return;
    if (ni->refs > 0)
        ni->refs--;
    ni->tick = ++ni->vol->tick;
    ni_evict(ni->vol);
}

int ni_write(ntfs_inode_t *ni)
{
    ni->gen++;
    return mft_write(ni->vol, ni->mft_no, ni->rec);
}

/* Forget a freed record (no references may exist). */
static void ni_forget(ntfs_vol_t *v, uint64_t no)
{
    ntfs_inode_t **pp = &v->inodes;
    while (*pp) {
        ntfs_inode_t *n = *pp;
        if (n->mft_no == no && !n->pinned) {
            *pp = n->next;
            free(n->rec);
            free(n);
            return;
        }
        pp = &n->next;
    }
}

void ni_drop_all(ntfs_vol_t *v)
{
    while (v->inodes) {
        ntfs_inode_t *n = v->inodes;
        v->inodes = n->next;
        free(n->rec);
        free(n);
    }
}

/* ======================================================================= */
/* attributes inside one record                                             */
/* ======================================================================= */
static bool name_eq(const uint8_t *a, const uint8_t *an, uint8_t alen, const uint16_t *name, uint8_t nlen)
{
    (void)a;
    if (alen != nlen)
        return false;
    for (int i = 0; i < nlen; i++)
        if (rd16(an + 2 * i) != name[i])
            return false;
    return true;
}

uint32_t rec_find(const uint8_t *rec, uint32_t type, const uint16_t *name, uint8_t nlen, int64_t lvcn, uint32_t start)
{
    uint32_t used = rd32(rec + MR_USED);
    uint32_t off = start ? start + rd32(rec + start + AH_LEN) : rd16(rec + MR_ATTR_OFS);
    while (off + 16 <= used) {
        const uint8_t *a = rec + off;
        uint32_t t = rd32(a);
        if (t == AT_END)
            break;
        uint32_t len = rd32(a + AH_LEN);
        if (len < 0x18 || off + len > used)
            break;
        if (t == type && name_eq(a, a + rd16(a + AH_NOFS), a[AH_NLEN], name, nlen)) {
            if (lvcn < 0)
                return off;
            if (a[AH_NONRES] ? (int64_t)rd64(a + AN_LVCN) == lvcn : lvcn == 0)
                return off;
        }
        off += len;
    }
    return 0;
}

uint32_t rec_free_space(const uint8_t *rec)
{
    return rd32(rec + MR_ALLOC) - rd32(rec + MR_USED);
}

int rec_resize_attr(uint8_t *rec, uint32_t off, uint32_t new_len)
{
    uint32_t used = rd32(rec + MR_USED), old = rd32(rec + off + AH_LEN);
    if (new_len == old)
        return 0;
    if (new_len > old && used + (new_len - old) > rd32(rec + MR_ALLOC))
        return -ENOSPC;
    memmove(rec + off + new_len, rec + off + old, used - off - old);
    wr32(rec + MR_USED, used + new_len - old);
    wr32(rec + off + AH_LEN, new_len);
    return 0;
}

int attr_resize_value(uint8_t *rec, uint32_t off, uint32_t new_vlen)
{
    uint8_t *a = rec + off;
    uint32_t vofs = rd16(a + AR_VOFS), old = rd32(a + AR_VLEN);
    int r = rec_resize_attr(rec, off, ALIGN8(vofs + new_vlen));
    if (r)
        return r;
    a = rec + off;
    if (new_vlen > old)
        memset(a + vofs + old, 0, new_vlen - old);
    wr32(a + AR_VLEN, new_vlen);
    return 0;
}

static int attr_order(const uint8_t *a, uint32_t type, const uint8_t *name, uint8_t nlen)
{
    uint32_t t = rd32(a);
    if (t != type)
        return t < type ? -1 : 1;
    uint8_t al = a[AH_NLEN];
    const uint8_t *an = a + rd16(a + AH_NOFS);
    for (int i = 0; i < al && i < nlen; i++) {
        uint16_t x = rd16(an + 2 * i), y = rd16(name + 2 * i);
        if (x != y)
            return x < y ? -1 : 1;
    }
    return al == nlen ? 0 : (al < nlen ? -1 : 1);
}

int rec_insert_attr(uint8_t *rec, const uint8_t *attr, uint32_t len, uint32_t *off_out)
{
    uint32_t used = rd32(rec + MR_USED);
    if (used + len > rd32(rec + MR_ALLOC))
        return -ENOSPC;
    uint32_t type = rd32(attr);
    const uint8_t *nm = attr + rd16(attr + AH_NOFS);
    uint32_t off = rd16(rec + MR_ATTR_OFS);
    while (off + 8 <= used && rd32(rec + off) != AT_END) {
        if (attr_order(rec + off, type, nm, attr[AH_NLEN]) > 0)
            break;
        off += rd32(rec + off + AH_LEN);
    }
    memmove(rec + off + len, rec + off, used - off);
    memcpy(rec + off, attr, len);
    uint16_t inst = rd16(rec + MR_NEXT_INST);
    wr16(rec + off + AH_INST, inst);
    wr16(rec + MR_NEXT_INST, (uint16_t)(inst + 1));
    wr32(rec + MR_USED, used + len);
    if (off_out)
        *off_out = off;
    return 0;
}

void rec_remove_attr(uint8_t *rec, uint32_t off)
{
    uint32_t used = rd32(rec + MR_USED), len = rd32(rec + off + AH_LEN);
    memmove(rec + off, rec + off + len, used - off - len);
    wr32(rec + MR_USED, used - len);
}

/* ======================================================================= */
/* attribute list / attribute search                                        */
/* ======================================================================= */
static int read_nonres_value(ntfs_vol_t *v, const uint8_t *a, uint8_t **buf, uint32_t *len)
{
    uint64_t ds = rd64(a + AN_DSIZE);
    if (ds > 1024 * 1024)
        return -EIO;
    uint64_t cap = (ds + v->cluster_size - 1) / v->cluster_size * v->cluster_size;
    ntfs_rl_t rl = { 0 };
    int r = rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, &rl);
    uint8_t *b = calloc(1, (size_t)cap + 1);
    if (!r && !b)
        r = -ENOMEM;
    for (uint64_t pos = 0; !r && pos < cap;) {
        int64_t lcn, cnt;
        if (rl_map(&rl, (int64_t)(pos / v->cluster_size), &lcn, &cnt)) {
            r = -EIO;
            break;
        }
        uint64_t n = (uint64_t)cnt * v->cluster_size;
        if (n > cap - pos)
            n = cap - pos;
        if (lcn >= 0)
            r = dev_read(v, (uint64_t)lcn * v->cluster_size, (uint32_t)n, b + pos);
        pos += n;
    }
    rl_free(&rl);
    if (r) {
        free(b);
        return r;
    }
    *buf = b;
    *len = (uint32_t)ds;
    return 0;
}

int alist_load(ntfs_inode_t *ni, uint8_t **buf, uint32_t *len)
{
    uint32_t off = rec_find(ni->rec, AT_ATTRIBUTE_LIST, NULL, 0, -1, 0);
    if (!off)
        return 0;
    uint8_t *a = ni->rec + off;
    if (!a[AH_NONRES]) {
        *len = rd32(a + AR_VLEN);
        *buf = malloc(*len ? *len : 1);
        if (!*buf)
            return -ENOMEM;
        memcpy(*buf, rv_value(a), *len);
        return 1;
    }
    int r = read_nonres_value(ni->vol, a, buf, len);
    return r ? r : 1;
}

int actx_find(ntfs_inode_t *ni, uint32_t type, const uint16_t *name, uint8_t nlen, int64_t vcn, ntfs_actx_t *c)
{
    memset(c, 0, sizeof(*c));
    c->ni = ni;
    uint8_t *al = NULL;
    uint32_t alen = 0;
    int r = alist_load(ni, &al, &alen);
    if (r < 0)
        return r;
    if (r == 0 || type == AT_ATTRIBUTE_LIST) {
        free(al);
        uint32_t off = rec_find(ni->rec, type, name, nlen, -1, 0);
        if (!off)
            return -ENOENT;
        c->rec = ni->rec;
        c->rec_no = ni->mft_no;
        c->off = off;
        return 0;
    }
    /* entry with the largest lowest_vcn <= vcn */
    uint64_t ref = 0;
    int64_t best = -1;
    for (uint32_t p = 0; p + 0x1A <= alen;) {
        uint16_t elen = rd16(al + p + 4);
        if (elen < 0x1A || p + elen > alen)
            break;
        const uint8_t *e = al + p;
        if (rd32(e) == type && e[6] == nlen) {
            bool eq = true;
            for (int i = 0; i < nlen; i++)
                if (rd16(e + e[7] + 2 * i) != name[i])
                    eq = false;
            int64_t lv = (int64_t)rd64(e + 8);
            if (eq && lv <= vcn && lv >= best) {
                best = lv;
                ref = rd64(e + 0x10);
            }
        }
        p += elen;
    }
    free(al);
    if (best < 0)
        return -ENOENT;
    if (MREF_NO(ref) == ni->mft_no) {
        c->rec = ni->rec;
        c->rec_no = ni->mft_no;
    } else {
        c->ext = malloc(ni->vol->rec_size);
        if (!c->ext)
            return -ENOMEM;
        r = mft_read(ni->vol, MREF_NO(ref), c->ext);
        if (r) {
            actx_put(c);
            return r;
        }
        c->rec = c->ext;
        c->rec_no = MREF_NO(ref);
    }
    c->off = rec_find(c->rec, type, name, nlen, best, 0);
    if (!c->off) {
        actx_put(c);
        return -EIO;
    }
    return 0;
}

int actx_commit(ntfs_actx_t *c)
{
    if (c->rec == c->ni->rec)
        return ni_write(c->ni);
    c->ni->gen++;
    return mft_write(c->ni->vol, c->rec_no, c->rec);
}

void actx_put(ntfs_actx_t *c)
{
    free(c->ext);
    c->ext = NULL;
}

/* ======================================================================= */
/* opened attributes: mapping, read, write, resize                          */
/* ======================================================================= */
int na_open(ntfs_attr_t *na, ntfs_inode_t *ni, uint32_t type, const uint16_t *name, uint8_t nlen)
{
    memset(na, 0, sizeof(*na));
    na->ni = ni;
    na->type = type;
    if (nlen > 8)
        return -EINVAL;
    if (nlen)
        memcpy(na->name, name, 2u * nlen);
    na->nlen = nlen;
    na->gen = 0;
    return na_refresh(na);
}

void na_close(ntfs_attr_t *na)
{
    rl_free(&na->rl);
    na->rl_valid = false;
}

int na_refresh(ntfs_attr_t *na)
{
    if (na->gen == na->ni->gen && na->gen)
        return 0;
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    uint8_t *a = actx_attr(&c);
    na->resident = !a[AH_NONRES];
    na->flags = rd16(a + AH_FLAGS);
    if (na->resident) {
        na->data_size = na->init_size = na->alloc_size = rd32(a + AR_VLEN);
        na->multi_extent = false;
    } else {
        na->alloc_size = rd64(a + AN_ALLOC);
        na->data_size = rd64(a + AN_DSIZE);
        na->init_size = rd64(a + AN_ISIZE);
        int64_t hv = (int64_t)rd64(a + AN_HVCN);
        uint64_t clusters = na->alloc_size / na->ni->vol->cluster_size;
        na->multi_extent = (uint64_t)(hv + 1) < clusters;
    }
    actx_put(&c);
    rl_free(&na->rl);
    na->rl_valid = false;
    na->gen = na->ni->gen;
    return 0;
}

int na_map(ntfs_attr_t *na, int64_t vcn, int64_t *lcn, int64_t *count)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (na->resident)
        return -EINVAL;
    if (!na->rl_valid || vcn < na->rl_lo || vcn > na->rl_hi) {
        ntfs_actx_t c;
        r = actx_find(na->ni, na->type, na->name, na->nlen, vcn, &c);
        if (r)
            return r;
        uint8_t *a = actx_attr(&c);
        if (!a[AH_NONRES]) {
            actx_put(&c);
            return -EIO;
        }
        rl_free(&na->rl);
        na->rl_lo = (int64_t)rd64(a + AN_LVCN);
        na->rl_hi = (int64_t)rd64(a + AN_HVCN);
        r = rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), na->rl_lo, &na->rl);
        actx_put(&c);
        if (r)
            return r;
        na->rl_valid = true;
        if (vcn < na->rl_lo || vcn > na->rl_hi)
            return -EIO;
    }
    if (rl_map(&na->rl, vcn, lcn, count))
        return -EIO;
    if (*count > na->rl_hi - vcn + 1)
        *count = na->rl_hi - vcn + 1;
    return 0;
}

static int na_io(ntfs_attr_t *na, uint64_t pos, size_t len, void *buf, bool wr)
{
    ntfs_vol_t *v = na->ni->vol;
    uint8_t *p = buf;
    while (len) {
        int64_t vcn = (int64_t)(pos / v->cluster_size), lcn, cnt;
        int r = na_map(na, vcn, &lcn, &cnt);
        if (r)
            return r;
        uint32_t in = (uint32_t)(pos % v->cluster_size);
        uint64_t avail = (uint64_t)cnt * v->cluster_size - in;
        size_t n = len < avail ? len : (size_t)avail;
        if (n > 0x40000000u)
            n = 0x40000000u;
        if (lcn < 0) {
            if (wr)
                return -EIO;
            memset(p, 0, n);
        } else {
            r = dev_rw_bytes(v, (uint64_t)lcn * v->cluster_size + in, (uint32_t)n, p, wr);
            if (r)
                return r;
        }
        p += n; pos += n; len -= n;
    }
    return 0;
}

int64_t na_pread(ntfs_attr_t *na, uint64_t pos, size_t len, void *buf)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (pos >= na->data_size)
        return 0;
    if (len > na->data_size - pos)
        len = (size_t)(na->data_size - pos);
    if (na->resident) {
        ntfs_actx_t c;
        r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
        if (r)
            return r;
        memcpy(buf, rv_value(actx_attr(&c)) + pos, len);
        actx_put(&c);
        return (int64_t)len;
    }
    if (na->flags & (AF_COMPRESSED | AF_ENCRYPTED))
        return -ENOTSUP;
    size_t in_init = 0;
    if (pos < na->init_size)
        in_init = len < na->init_size - pos ? len : (size_t)(na->init_size - pos);
    if (in_init) {
        r = na_io(na, pos, in_init, buf, false);
        if (r)
            return r;
    }
    memset((uint8_t *)buf + in_init, 0, len - in_init);
    return (int64_t)len;
}

int na_write_raw(ntfs_attr_t *na, uint64_t pos, size_t len, const void *buf)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (na->resident) {
        ntfs_actx_t c;
        r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
        if (r)
            return r;
        uint8_t *a = actx_attr(&c);
        if (pos + len > rd32(a + AR_VLEN)) {
            actx_put(&c);
            return -EINVAL;
        }
        memcpy(rv_value(a) + pos, buf, len);
        r = actx_commit(&c);
        actx_put(&c);
        return r;
    }
    if (pos + len > na->alloc_size)
        return -EINVAL;
    return na_io(na, pos, len, (void *)buf, true);
}

/* Write header sizes of the first extent. */
static int na_set_sizes(ntfs_attr_t *na, uint64_t data, uint64_t init)
{
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    uint8_t *a = actx_attr(&c);
    wr64(a + AN_DSIZE, data);
    wr64(a + AN_ISIZE, init);
    r = actx_commit(&c);
    actx_put(&c);
    if (!r)
        r = na_refresh(na);
    return r;
}

/* Replace the mapping pairs of a single-extent non-resident attribute with
 * rl. Updates highest_vcn and allocated size. */
static int na_store_rl(ntfs_attr_t *na, ntfs_actx_t *c, const ntfs_rl_t *rl, int64_t alloc_delta_real)
{
    ntfs_vol_t *v = na->ni->vol;
    uint8_t *a = actx_attr(c);
    uint32_t mpofs = rd16(a + AN_MPOFS);
    uint32_t mpsz = rl_encoded_size(rl, 0);
    int r = rec_resize_attr(c->rec, c->off, ALIGN8(mpofs + mpsz));
    if (r)
        return r;
    a = actx_attr(c);
    r = rl_encode(rl, 0, a + mpofs, rd32(a + AH_LEN) - mpofs);
    if (r)
        return r;
    int64_t end = rl_vcn_end(rl);
    wr64(a + AN_HVCN, (uint64_t)(end - 1));
    wr64(a + AN_ALLOC, (uint64_t)end * v->cluster_size);
    if (rd16(a + AH_FLAGS) & (AF_SPARSE | AF_COMPRESSED)) {
        int64_t cs = (int64_t)rd64(a + AN_CSIZE) + alloc_delta_real * v->cluster_size;
        wr64(a + AN_CSIZE, (uint64_t)(cs < 0 ? 0 : cs));
    }
    return 0;
}

static int na_load_rl(ntfs_attr_t *na, ntfs_actx_t *c, ntfs_rl_t *rl)
{
    (void)na;
    uint8_t *a = actx_attr(c);
    memset(rl, 0, sizeof(*rl));
    return rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, rl);
}

static void free_runs(ntfs_vol_t *v, const ntfs_rl_t *rl, size_t from)
{
    for (size_t i = from; i < rl->n; i++)
        if (rl->r[i].lcn >= 0)
            cl_free(v, rl->r[i].lcn, rl->r[i].len);
}

/* Grow the allocation to `clusters` clusters (non-sparse). */
static int na_grow_alloc(ntfs_attr_t *na, int64_t clusters)
{
    ntfs_vol_t *v = na->ni->vol;
    if (na->multi_extent)
        return -EFBIG;
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    ntfs_rl_t rl;
    r = na_load_rl(na, &c, &rl);
    int64_t cur = rl_vcn_end(&rl);
    if (!r && clusters > cur) {
        int64_t hint = -1;
        for (size_t i = rl.n; i-- > 0;)
            if (rl.r[i].lcn >= 0) {
                hint = rl.r[i].lcn + rl.r[i].len;
                break;
            }
        size_t old_n = rl.n;
        ntfs_rl_t add = { 0 };
        r = cl_alloc(v, clusters - cur, hint, &add, cur);
        for (size_t i = 0; !r && i < add.n; i++)
            r = rl_push(&rl, add.r[i].vcn, add.r[i].lcn, add.r[i].len);
        if (!r)
            r = na_store_rl(na, &c, &rl, clusters - cur);
        if (!r)
            r = actx_commit(&c);
        if (r)
            free_runs(v, &add, 0);
        (void)old_n;
        rl_free(&add);
    }
    rl_free(&rl);
    actx_put(&c);
    na->gen = 0;
    int r2 = na_refresh(na);
    return r ? r : r2;
}

/* Allocate real clusters for sparse runs inside [vfrom, vto]. */
static int na_fill_holes(ntfs_attr_t *na, int64_t vfrom, int64_t vto)
{
    ntfs_vol_t *v = na->ni->vol;
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    ntfs_rl_t rl, out = { 0 }, added = { 0 };
    r = na_load_rl(na, &c, &rl);
    bool any = false;
    for (size_t i = 0; !r && i < rl.n; i++) {
        ntfs_run_t run = rl.r[i];
        int64_t s = run.vcn, e = run.vcn + run.len - 1;
        if (run.lcn >= 0 || e < vfrom || s > vto) {
            r = rl_push(&out, run.vcn, run.lcn, run.len);
            continue;
        }
        if (na->multi_extent) {
            r = -EFBIG;
            break;
        }
        any = true;
        int64_t hs = s < vfrom ? vfrom : s, he = e > vto ? vto : e;
        if (hs > s)
            r = rl_push(&out, s, -1, hs - s);
        ntfs_rl_t got = { 0 };
        if (!r)
            r = cl_alloc(v, he - hs + 1, -1, &got, hs);
        for (size_t k = 0; !r && k < got.n; k++) {
            r = rl_push(&out, got.r[k].vcn, got.r[k].lcn, got.r[k].len);
            if (!r)
                r = rl_push(&added, got.r[k].vcn, got.r[k].lcn, got.r[k].len);
        }
        rl_free(&got);
        if (!r && he < e)
            r = rl_push(&out, he + 1, -1, e - he);
    }
    if (!r && any) {
        /* zero the new clusters so partial writes leave no garbage */
        uint8_t *z = calloc(1, v->cluster_size);
        if (!z)
            r = -ENOMEM;
        for (size_t i = 0; !r && i < added.n; i++)
            for (int64_t k = 0; !r && k < added.r[i].len; k++)
                r = dev_write(v, (uint64_t)(added.r[i].lcn + k) * v->cluster_size, v->cluster_size, z);
        free(z);
        int64_t real = 0;
        for (size_t i = 0; i < added.n; i++)
            real += added.r[i].len;
        if (!r) {
            /* allocated size stays; only compressed size grows */
            uint8_t *a = actx_attr(&c);
            uint64_t alloc = rd64(a + AN_ALLOC);
            r = na_store_rl(na, &c, &out, real);
            if (!r)
                wr64(actx_attr(&c) + AN_ALLOC, alloc);
        }
        if (!r)
            r = actx_commit(&c);
        if (r)
            free_runs(v, &added, 0);
    }
    rl_free(&rl);
    rl_free(&out);
    rl_free(&added);
    actx_put(&c);
    na->gen = 0;
    int r2 = na_refresh(na);
    return r ? r : r2;
}

/* Shrink the allocation to `clusters`. */
static int na_shrink_alloc(ntfs_attr_t *na, int64_t clusters)
{
    ntfs_vol_t *v = na->ni->vol;
    if (na->multi_extent)
        return -EFBIG;
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    ntfs_rl_t rl, keep = { 0 }, drop = { 0 };
    r = na_load_rl(na, &c, &rl);
    int64_t real = 0;
    for (size_t i = 0; !r && i < rl.n; i++) {
        ntfs_run_t run = rl.r[i];
        if (run.vcn + run.len <= clusters) {
            r = rl_push(&keep, run.vcn, run.lcn, run.len);
        } else if (run.vcn >= clusters) {
            r = rl_push(&drop, run.vcn, run.lcn, run.len);
        } else {
            int64_t k = clusters - run.vcn;
            r = rl_push(&keep, run.vcn, run.lcn, k);
            if (!r)
                r = rl_push(&drop, clusters, run.lcn < 0 ? -1 : run.lcn + k, run.len - k);
        }
    }
    for (size_t i = 0; i < drop.n; i++)
        if (drop.r[i].lcn >= 0)
            real += drop.r[i].len;
    if (!r)
        r = na_store_rl(na, &c, &keep, -real);
    if (!r)
        r = actx_commit(&c);
    if (!r)
        free_runs(v, &drop, 0);
    rl_free(&rl);
    rl_free(&keep);
    rl_free(&drop);
    actx_put(&c);
    na->gen = 0;
    int r2 = na_refresh(na);
    return r ? r : r2;
}

/* Turn a resident attribute into a non-resident one. */
int na_make_nonres(ntfs_attr_t *na)
{
    ntfs_vol_t *v = na->ni->vol;
    ntfs_actx_t c;
    int r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
    if (r)
        return r;
    uint8_t *a = actx_attr(&c);
    uint32_t vlen = rd32(a + AR_VLEN);
    uint8_t nlen = a[AH_NLEN];
    uint16_t inst = rd16(a + AH_INST);
    uint8_t *val = malloc(vlen + 16);
    if (!val) {
        actx_put(&c);
        return -ENOMEM;
    }
    memcpy(val, rv_value(a), vlen);
    uint16_t name[8];
    for (int i = 0; i < nlen && i < 8; i++)
        name[i] = rd16(a + rd16(a + AH_NOFS) + 2 * i);

    int64_t clusters = (vlen + v->cluster_size - 1) / v->cluster_size;
    ntfs_rl_t rl = { 0 };
    if (clusters)
        r = cl_alloc(v, clusters, -1, &rl, 0);
    for (size_t i = 0; !r && i < rl.n; i++) {
        uint64_t boff = (uint64_t)rl.r[i].vcn * v->cluster_size;
        uint64_t n = (uint64_t)rl.r[i].len * v->cluster_size;
        if (boff + n > vlen)
            n = vlen - boff;
        r = dev_rw_bytes(v, (uint64_t)rl.r[i].lcn * v->cluster_size, (uint32_t)n, val + boff, true);
    }
    uint32_t mpofs = ALIGN8(0x40u + 2u * nlen);
    uint32_t len = ALIGN8(mpofs + rl_encoded_size(&rl, 0));
    if (!r)
        r = rec_resize_attr(c.rec, c.off, len);
    if (!r) {
        a = actx_attr(&c);
        memset(a + 8, 0, len - 8);
        a[AH_NONRES] = 1;
        a[AH_NLEN] = nlen;
        wr16(a + AH_NOFS, 0x40);
        wr16(a + AH_INST, inst);
        for (int i = 0; i < nlen; i++)
            wr16(a + 0x40 + 2 * i, name[i]);
        wr64(a + AN_LVCN, 0);
        wr64(a + AN_HVCN, (uint64_t)(clusters - 1));
        wr16(a + AN_MPOFS, (uint16_t)mpofs);
        wr64(a + AN_ALLOC, (uint64_t)clusters * v->cluster_size);
        wr64(a + AN_DSIZE, vlen);
        wr64(a + AN_ISIZE, vlen);
        r = rl_encode(&rl, 0, a + mpofs, len - mpofs);
    }
    if (!r)
        r = actx_commit(&c);
    if (r)
        free_runs(v, &rl, 0);
    rl_free(&rl);
    free(val);
    actx_put(&c);
    na->gen = 0;
    int r2 = na_refresh(na);
    return r ? r : r2;
}

static int na_zero_range(ntfs_attr_t *na, uint64_t from, uint64_t to)
{
    ntfs_vol_t *v = na->ni->vol;
    uint8_t *z = NULL;
    int r = 0;
    while (!r && from < to) {
        int64_t lcn, cnt;
        r = na_map(na, (int64_t)(from / v->cluster_size), &lcn, &cnt);
        if (r)
            break;
        uint64_t in = from % v->cluster_size;
        uint64_t n = (uint64_t)cnt * v->cluster_size - in;
        if (n > to - from)
            n = to - from;
        if (lcn >= 0) {
            if (!z && !(z = calloc(1, 4096))) {
                r = -ENOMEM;
                break;
            }
            uint64_t doff = (uint64_t)lcn * v->cluster_size + in;
            for (uint64_t k = 0; !r && k < n;) {
                uint32_t m = (uint32_t)(n - k > 4096 ? 4096 : n - k);
                r = dev_rw_bytes(v, doff + k, m, z, true);
                k += m;
            }
        }
        from += n;
    }
    free(z);
    return r;
}

int64_t na_pwrite(ntfs_attr_t *na, uint64_t pos, size_t len, const void *buf)
{
    ntfs_vol_t *v = na->ni->vol;
    int r = na_refresh(na);
    if (r)
        return r;
    if (v->ro)
        return -EROFS;
    if (na->flags & (AF_COMPRESSED | AF_ENCRYPTED))
        return -ENOTSUP;
    if (len == 0)
        return 0;
    uint64_t end = pos + len;
    if (na->resident) {
        ntfs_actx_t c;
        r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
        if (r)
            return r;
        uint8_t *a = actx_attr(&c);
        if (end > rd32(a + AR_VLEN))
            r = attr_resize_value(c.rec, c.off, (uint32_t)end);
        if (r == 0 && end <= 0xFFFFFFFFu) {
            memcpy(rv_value(actx_attr(&c)) + pos, buf, len);
            r = actx_commit(&c);
            actx_put(&c);
            na->gen = 0;
            na_refresh(na);
            return r ? r : (int64_t)len;
        }
        actx_put(&c);
        if (r != -ENOSPC)
            return r;
        r = na_make_nonres(na);
        if (r)
            return r;
    }
    int64_t cs = v->cluster_size;
    int64_t need = (int64_t)((end + cs - 1) / cs);
    if ((uint64_t)need * cs > na->alloc_size) {
        /* Appending: allocate ahead (1/8 of the size, 256 KiB..4 MiB) so a
         * stream of small writes does not touch $Bitmap and the runlist
         * every time. ntfs_close() trims the excess again. */
        int64_t extra = 0;
        if (pos >= na->data_size) {
            extra = need / 8;
            int64_t lo = (int64_t)(256 * 1024) / cs, hi = (int64_t)(4 * 1024 * 1024) / cs;
            if (extra < lo) extra = lo;
            if (extra > hi) extra = hi;
            if ((uint64_t)extra > v->free_clusters / 2)
                extra = (int64_t)(v->free_clusters / 2);
        }
        r = na_grow_alloc(na, need + extra);
        if (r == -ENOSPC && extra)
            r = na_grow_alloc(na, need);
        if (r)
            return r;
    }
    r = na_fill_holes(na, (int64_t)(pos / cs), (int64_t)((end - 1) / cs));
    if (r)
        return r;
    if (pos > na->init_size) {
        r = na_zero_range(na, na->init_size, pos);
        if (r)
            return r;
    }
    r = na_io(na, pos, len, (void *)buf, true);
    if (r)
        return r;
    uint64_t ds = na->data_size > end ? na->data_size : end;
    uint64_t is = na->init_size > end ? na->init_size : end;
    if (ds != na->data_size || is != na->init_size) {
        r = na_set_sizes(na, ds, is);
        if (r)
            return r;
    }
    return (int64_t)len;
}

int na_truncate(ntfs_attr_t *na, uint64_t size)
{
    ntfs_vol_t *v = na->ni->vol;
    int r = na_refresh(na);
    if (r)
        return r;
    if (v->ro)
        return -EROFS;
    if (na->flags & (AF_COMPRESSED | AF_ENCRYPTED))
        return -ENOTSUP;
    if (na->resident) {
        if (size <= 0xFFFFFFFFu) {
            ntfs_actx_t c;
            r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
            if (r)
                return r;
            r = attr_resize_value(c.rec, c.off, (uint32_t)size);
            if (!r)
                r = actx_commit(&c);
            actx_put(&c);
            na->gen = 0;
            na_refresh(na);
            if (r != -ENOSPC)
                return r;
        }
        r = na_make_nonres(na);
        if (r)
            return r;
    }
    int64_t cs = v->cluster_size;
    int64_t need = (int64_t)((size + cs - 1) / cs);
    int64_t have = (int64_t)(na->alloc_size / cs);
    if (need > have)
        r = na_grow_alloc(na, need);
    else if (need < have)
        r = na_shrink_alloc(na, need);
    if (r)
        return r;
    uint64_t is = na->init_size < size ? na->init_size : size;
    return na_set_sizes(na, size, is);
}

/* Give back clusters allocated beyond the end of the data. */
int na_trim(ntfs_attr_t *na)
{
    int r = na_refresh(na);
    if (r || na->resident || na->multi_extent || na->ni->vol->ro)
        return r;
    int64_t cs = na->ni->vol->cluster_size;
    int64_t keep = (int64_t)((na->data_size + cs - 1) / cs);
    if ((uint64_t)keep * cs >= na->alloc_size)
        return 0;
    int64_t lcn = -1, cnt;
    if (na_map(na, keep, &lcn, &cnt))
        lcn = -1;
    r = na_shrink_alloc(na, keep);
    /* continue allocating right where this file ends, so consecutive files
     * stay packed instead of leaving look-ahead sized gaps */
    if (!r && lcn >= 0)
        na->ni->vol->alloc_hint = lcn;
    return r;
}

int na_extend_zeroed(ntfs_attr_t *na, uint64_t size)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (size <= na->data_size)
        return 0;
    uint8_t z = 0;
    int64_t w = na_pwrite(na, size - 1, 1, &z);
    return w < 0 ? (int)w : 0;
}

/* Free the clusters of every non-resident attribute of an inode (all
 * extents) and the extension records. */
int na_free_all_clusters(ntfs_inode_t *ni)
{
    ntfs_vol_t *v = ni->vol;
    uint8_t *al = NULL;
    uint32_t alen = 0;
    int r = alist_load(ni, &al, &alen);
    if (r < 0)
        return r;
    uint8_t *ext = malloc(v->rec_size);
    if (!ext) {
        free(al);
        return -ENOMEM;
    }
    /* records: base + distinct extension records */
    uint64_t done[16];
    int ndone = 0;
    for (int pass = 0;; pass++) {
        uint8_t *rec = NULL;
        uint64_t recno = 0;
        if (pass == 0) {
            rec = ni->rec;
            recno = ni->mft_no;
        } else {
            /* find next unseen extension record in the list */
            bool found = false;
            for (uint32_t p = 0; al && p + 0x1A <= alen; p += rd16(al + p + 4)) {
                uint16_t el = rd16(al + p + 4);
                if (el < 0x1A)
                    break;
                uint64_t no = MREF_NO(rd64(al + p + 0x10));
                if (no == ni->mft_no)
                    continue;
                bool seen = false;
                for (int k = 0; k < ndone; k++)
                    if (done[k] == no)
                        seen = true;
                if (!seen) {
                    recno = no;
                    found = true;
                    break;
                }
            }
            if (!found || ndone >= 16)
                break;
            done[ndone++] = recno;
            if (mft_read(v, recno, ext))
                continue;
            rec = ext;
        }
        uint32_t used = rd32(rec + MR_USED);
        for (uint32_t off = rd16(rec + MR_ATTR_OFS); off + 16 <= used && rd32(rec + off) != AT_END;
             off += rd32(rec + off + AH_LEN)) {
            uint8_t *a = rec + off;
            if (rd32(a + AH_LEN) < 0x18)
                break;
            if (!a[AH_NONRES])
                continue;
            ntfs_rl_t rl = { 0 };
            if (!rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), (int64_t)rd64(a + AN_LVCN), &rl))
                free_runs(v, &rl, 0);
            rl_free(&rl);
        }
        if (pass > 0)
            mft_free(v, recno);
    }
    free(ext);
    free(al);
    return 0;
}

/* ======================================================================= */
/* metadata page cache                                                      */
/* ======================================================================= */
uint8_t *page_get(ntfs_vol_t *v, ntfs_attr_t *na, int64_t page, bool fixup, bool noread, int *err)
{
    ntfs_page_t *victim = NULL;
    for (int i = 0; i < NTFS_CACHE_PAGES; i++) {
        ntfs_page_t *p = &v->pages[i];
        if (p->valid && p->mft_no == na->ni->mft_no && p->type == na->type && p->page == page) {
            p->pins++;
            p->tick = ++v->tick;
            if (noread)
                memset(p->data, 0, NTFS_PAGE_SIZE);
            return p->data;
        }
        if (p->pins)
            continue;
        if (!victim)
            victim = p;
        else if (victim->valid && (!p->valid || p->tick < victim->tick))
            victim = p;
    }
    if (!victim) {
        *err = -ENOMEM;
        return NULL;
    }
    if (!victim->data) {
        victim->data = malloc(NTFS_PAGE_SIZE);
        if (!victim->data) {
            *err = -ENOMEM;
            return NULL;
        }
    }
    victim->valid = false;
    if (noread) {
        memset(victim->data, 0, NTFS_PAGE_SIZE);
    } else {
        int64_t n = na_pread(na, (uint64_t)page * NTFS_PAGE_SIZE, NTFS_PAGE_SIZE, victim->data);
        if (n < 0) {
            *err = (int)n;
            return NULL;
        }
        if (n < NTFS_PAGE_SIZE)
            memset(victim->data + n, 0, NTFS_PAGE_SIZE - (size_t)n);
        if (fixup) {
            if (memcmp(victim->data, "INDX", 4) || fixup_remove(victim->data, NTFS_PAGE_SIZE, 512)) {
                *err = -EIO;
                return NULL;
            }
        }
    }
    victim->mft_no = na->ni->mft_no;
    victim->type = na->type;
    victim->page = page;
    victim->pins = 1;
    victim->tick = ++v->tick;
    victim->valid = true;
    return victim->data;
}

static ntfs_page_t *page_of(ntfs_vol_t *v, uint8_t *data)
{
    for (int i = 0; i < NTFS_CACHE_PAGES; i++)
        if (v->pages[i].data == data)
            return &v->pages[i];
    return NULL;
}

void page_put(ntfs_vol_t *v, uint8_t *data)
{
    ntfs_page_t *p = page_of(v, data);
    if (p && p->pins)
        p->pins--;
}

int page_write(ntfs_vol_t *v, ntfs_attr_t *na, uint8_t *data, uint32_t off, uint32_t len, bool fixup)
{
    ntfs_page_t *p = page_of(v, data);
    if (!p)
        return -EINVAL;
    uint64_t base = (uint64_t)p->page * NTFS_PAGE_SIZE;
    int r = na_refresh(na);
    if (r)
        return r;
    if (fixup) {
        fixup_apply(data, NTFS_PAGE_SIZE, 512);
        r = na_write_raw(na, base, NTFS_PAGE_SIZE, data);
        fixup_remove(data, NTFS_PAGE_SIZE, 512);
        return r;
    }
    uint32_t ss = v->sector_size;
    uint32_t s = off / ss * ss, e = (off + len + ss - 1) / ss * ss;
    if (e > NTFS_PAGE_SIZE)
        e = NTFS_PAGE_SIZE;
    if (base + e > na->alloc_size)
        e = (uint32_t)(na->alloc_size - base);
    if (na->resident)
        e = (uint32_t)(na->data_size - base < e ? na->data_size - base : e);
    if (e <= s)
        return 0;
    return na_write_raw(na, base + s, e - s, data + s);
}

void page_invalidate(ntfs_vol_t *v, uint64_t mft_no)
{
    for (int i = 0; i < NTFS_CACHE_PAGES; i++)
        if (v->pages[i].valid && v->pages[i].mft_no == mft_no && !v->pages[i].pins)
            v->pages[i].valid = false;
}

/* ======================================================================= */
/* bitmaps                                                                  */
/* ======================================================================= */
int bmp_test(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t bit)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (bit / 8 >= na->data_size)
        return 1;
    if (na->resident) {
        uint8_t b;
        int64_t n = na_pread(na, bit / 8, 1, &b);
        if (n < 0)
            return (int)n;
        return (b >> (bit % 8)) & 1;
    }
    int err = 0;
    uint8_t *pg = page_get(v, na, (int64_t)(bit / 8 / NTFS_PAGE_SIZE), false, false, &err);
    if (!pg)
        return err;
    int res = (pg[(bit / 8) % NTFS_PAGE_SIZE] >> (bit % 8)) & 1;
    page_put(v, pg);
    return res;
}

int bmp_set(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t bit, uint64_t count, bool val)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (na->resident) {
        ntfs_actx_t c;
        r = actx_find(na->ni, na->type, na->name, na->nlen, 0, &c);
        if (r)
            return r;
        uint8_t *a = actx_attr(&c), *b = rv_value(a);
        if ((bit + count + 7) / 8 > rd32(a + AR_VLEN)) {
            actx_put(&c);
            return -EINVAL;
        }
        for (uint64_t i = bit; i < bit + count; i++) {
            if (val)
                b[i / 8] |= (uint8_t)(1u << (i % 8));
            else
                b[i / 8] &= (uint8_t)~(1u << (i % 8));
        }
        r = actx_commit(&c);
        actx_put(&c);
        return r;
    }
    while (count) {
        int64_t page = (int64_t)(bit / 8 / NTFS_PAGE_SIZE);
        uint64_t first = (uint64_t)page * NTFS_PAGE_SIZE * 8;
        uint64_t n = first + NTFS_PAGE_SIZE * 8 - bit;
        if (n > count)
            n = count;
        int err = 0;
        uint8_t *pg = page_get(v, na, page, false, false, &err);
        if (!pg)
            return err;
        for (uint64_t i = bit - first; i < bit - first + n; i++) {
            if (val)
                pg[i / 8] |= (uint8_t)(1u << (i % 8));
            else
                pg[i / 8] &= (uint8_t)~(1u << (i % 8));
        }
        uint32_t bo = (uint32_t)((bit - first) / 8), be = (uint32_t)((bit - first + n + 7) / 8);
        r = page_write(v, na, pg, bo, be - bo, false);
        page_put(v, pg);
        if (r)
            return r;
        bit += n;
        count -= n;
    }
    return 0;
}

/* First clear bit in [start, limit), or -ENOSPC. */
int64_t bmp_find_zero(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t start, uint64_t limit)
{
    int r = na_refresh(na);
    if (r)
        return r;
    if (limit > na->data_size * 8)
        limit = na->data_size * 8;
    if (na->resident) {
        for (uint64_t b = start; b < limit; b++) {
            int t = bmp_test(v, na, b);
            if (t < 0)
                return t;
            if (!t)
                return (int64_t)b;
        }
        return -ENOSPC;
    }
    uint64_t b = start;
    while (b < limit) {
        int64_t page = (int64_t)(b / 8 / NTFS_PAGE_SIZE);
        uint64_t first = (uint64_t)page * NTFS_PAGE_SIZE * 8;
        int err = 0;
        uint8_t *pg = page_get(v, na, page, false, false, &err);
        if (!pg)
            return err;
        uint64_t pend = first + NTFS_PAGE_SIZE * 8;
        if (pend > limit)
            pend = limit;
        while (b < pend) {
            uint32_t i = (uint32_t)(b - first);
            if ((i % 8) == 0 && pg[i / 8] == 0xFF) {
                b += 8;
                continue;
            }
            if (!((pg[i / 8] >> (i % 8)) & 1)) {
                page_put(v, pg);
                return (int64_t)b;
            }
            b++;
        }
        page_put(v, pg);
    }
    return -ENOSPC;
}

/* Number of clear bits starting at `bit`, at most max. */
static int64_t bmp_zero_run(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t bit, uint64_t max, uint64_t limit)
{
    uint64_t n = 0;
    while (n < max && bit + n < limit) {
        uint64_t b = bit + n;
        int64_t page = (int64_t)(b / 8 / NTFS_PAGE_SIZE);
        uint64_t first = (uint64_t)page * NTFS_PAGE_SIZE * 8;
        int err = 0;
        uint8_t *pg = page_get(v, na, page, false, false, &err);
        if (!pg)
            return err;
        uint64_t pend = first + NTFS_PAGE_SIZE * 8;
        bool stop = false;
        while (n < max && bit + n < limit && bit + n < pend) {
            uint32_t i = (uint32_t)(bit + n - first);
            if ((i % 8) == 0 && pg[i / 8] == 0 && max - n >= 8 && bit + n + 8 <= limit) {
                n += 8;
                continue;
            }
            if ((pg[i / 8] >> (i % 8)) & 1) {
                stop = true;
                break;
            }
            n++;
        }
        page_put(v, pg);
        if (stop)
            break;
    }
    return (int64_t)n;
}

/* ======================================================================= */
/* cluster allocation                                                       */
/* ======================================================================= */
int cl_alloc(ntfs_vol_t *v, int64_t count, int64_t hint, ntfs_rl_t *out, int64_t vcn)
{
    if (count <= 0)
        return 0;
    if ((uint64_t)count > v->free_clusters)
        return -ENOSPC;
    uint64_t nr = v->nr_clusters;
    uint64_t pos = (hint >= 0 && (uint64_t)hint < nr) ? (uint64_t)hint : (uint64_t)v->alloc_hint;
    if (pos >= nr)
        pos = 0;
    uint64_t start = pos;
    bool wrapped = false;
    int64_t got = 0;
    ntfs_rl_t mine = { 0 };
    int r = 0;
    while (got < count) {
        uint64_t lim = wrapped ? start : nr;
        int64_t z = bmp_find_zero(v, &v->clbmp, pos, lim);
        if (z == -ENOSPC) {
            if (wrapped) {
                r = -ENOSPC;
                break;
            }
            wrapped = true;
            pos = 0;
            continue;
        }
        if (z < 0) {
            r = (int)z;
            break;
        }
        int64_t n = bmp_zero_run(v, &v->clbmp, (uint64_t)z, (uint64_t)(count - got), lim);
        if (n <= 0) {
            r = n < 0 ? (int)n : -EIO;
            break;
        }
        r = bmp_set(v, &v->clbmp, (uint64_t)z, (uint64_t)n, true);
        if (!r)
            r = rl_push(&mine, vcn + got, z, n);
        if (r)
            break;
        v->free_clusters -= (uint64_t)n;
        got += n;
        pos = (uint64_t)z + (uint64_t)n;
    }
    if (r) {
        free_runs(v, &mine, 0);
        rl_free(&mine);
        return r;
    }
    v->alloc_hint = (int64_t)pos;
    for (size_t i = 0; !r && i < mine.n; i++)
        r = rl_push(out, mine.r[i].vcn, mine.r[i].lcn, mine.r[i].len);
    rl_free(&mine);
    return r;
}

int cl_free(ntfs_vol_t *v, int64_t lcn, int64_t count)
{
    int r = bmp_set(v, &v->clbmp, (uint64_t)lcn, (uint64_t)count, false);
    if (!r)
        v->free_clusters += (uint64_t)count;
    return r;
}

int cl_count_free(ntfs_vol_t *v)
{
    uint64_t nr = v->nr_clusters, used = 0;
    for (uint64_t b = 0; b < nr;) {
        int64_t page = (int64_t)(b / 8 / NTFS_PAGE_SIZE);
        int err = 0;
        uint8_t *pg = page_get(v, &v->clbmp, page, false, false, &err);
        if (!pg)
            return err;
        uint64_t first = (uint64_t)page * NTFS_PAGE_SIZE * 8;
        uint64_t pend = first + NTFS_PAGE_SIZE * 8 > nr ? nr : first + NTFS_PAGE_SIZE * 8;
        for (; b < pend; b++) {
            uint32_t i = (uint32_t)(b - first);
            if ((i % 8) == 0 && b + 8 <= pend) {
                uint8_t x = pg[i / 8];
                while (x) {
                    used += x & 1;
                    x >>= 1;
                }
                b += 7;
                continue;
            }
            used += (pg[i / 8] >> (i % 8)) & 1;
        }
        page_put(v, pg);
    }
    v->free_clusters = nr - used;
    return 0;
}

/* ======================================================================= */
/* MFT record allocation                                                    */
/* ======================================================================= */
static void mft_format(ntfs_vol_t *v, uint8_t *b, uint16_t seq)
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

static int mft_extend(ntfs_vol_t *v)
{
    ntfs_attr_t md;
    int r = na_open(&md, v->mft_ni, AT_DATA, NULL, 0);
    if (r)
        return r;
    if (md.multi_extent) {
        na_close(&md);
        return -ENOSPC;
    }
    uint64_t old_recs = md.data_size / v->rec_size;
    uint64_t add = 64;
    if (add * v->rec_size < v->cluster_size)
        add = v->cluster_size / v->rec_size;
    uint64_t new_size = (old_recs + add) * v->rec_size;
    int64_t need = (int64_t)((new_size + v->cluster_size - 1) / v->cluster_size);
    if ((uint64_t)need * v->cluster_size > md.alloc_size) {
        int64_t hint = v->alloc_hint;
        int64_t lcn, cnt;
        if (!rl_map(&v->mft_rl, rl_vcn_end(&v->mft_rl) - 1, &lcn, &cnt) && lcn >= 0)
            hint = lcn + 1;
        int64_t save = v->alloc_hint;
        v->alloc_hint = hint;
        r = na_grow_alloc(&md, need);
        v->alloc_hint = save;
        if (r) {
            na_close(&md);
            return r;
        }
    }
    /* new mapping */
    ntfs_actx_t c;
    r = actx_find(v->mft_ni, AT_DATA, NULL, 0, 0, &c);
    if (!r) {
        ntfs_rl_t rl = { 0 };
        uint8_t *a = actx_attr(&c);
        r = rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, &rl);
        if (!r) {
            rl_free(&v->mft_rl);
            v->mft_rl = rl;
        } else {
            rl_free(&rl);
        }
        actx_put(&c);
    }
    uint8_t *b = malloc(v->rec_size);
    if (!b)
        r = -ENOMEM;
    for (uint64_t i = old_recs; !r && i < old_recs + add; i++) {
        mft_format(v, b, 1);
        r = mft_write(v, i, b);
    }
    free(b);
    if (!r)
        r = na_set_sizes(&md, new_size, new_size);
    na_close(&md);
    if (r)
        return r;
    v->mft_records = old_recs + add;
    uint64_t need_bytes = ALIGN8((v->mft_records + 7) / 8);
    return na_extend_zeroed(&v->mftbmp, need_bytes);
}

int mft_alloc(ntfs_vol_t *v, uint64_t *no, uint16_t *seq)
{
    if (v->ro)
        return -EROFS;
    int64_t z = -ENOSPC;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint64_t start = v->mft_hint < NTFS_FIRST_USER_MFT ? NTFS_FIRST_USER_MFT : v->mft_hint;
        z = bmp_find_zero(v, &v->mftbmp, start, v->mft_records);
        if (z == -ENOSPC && start > NTFS_FIRST_USER_MFT)
            z = bmp_find_zero(v, &v->mftbmp, NTFS_FIRST_USER_MFT, v->mft_records);
        if (z != -ENOSPC)
            break;
        int r = mft_extend(v);
        if (r)
            return r;
    }
    if (z < 0)
        return (int)z;
    int r = bmp_set(v, &v->mftbmp, (uint64_t)z, 1, true);
    if (r)
        return r;
    uint8_t *b = malloc(v->rec_size);
    if (!b)
        return -ENOMEM;
    uint16_t s = 1;
    if (!mft_read(v, (uint64_t)z, b)) {
        if (rd16(b + MR_FLAGS) & MFT_REC_IN_USE) {
            free(b);
            return -EIO;
        }
        s = rd16(b + MR_SEQ);
        if (s == 0)
            s = 1;
    }
    free(b);
    v->mft_hint = (uint64_t)z + 1;
    *no = (uint64_t)z;
    *seq = s;
    ni_forget(v, (uint64_t)z);
    return 0;
}

int mft_free(ntfs_vol_t *v, uint64_t no)
{
    uint8_t *b = malloc(v->rec_size);
    if (!b)
        return -ENOMEM;
    int r = mft_read(v, no, b);
    if (!r) {
        uint16_t s = (uint16_t)(rd16(b + MR_SEQ) + 1);
        if (s == 0)
            s = 1;
        wr16(b + MR_SEQ, s);
        wr16(b + MR_FLAGS, 0);
        r = mft_write(v, no, b);
    }
    free(b);
    if (!r)
        r = bmp_set(v, &v->mftbmp, no, 1, false);
    if (no < v->mft_hint)
        v->mft_hint = no;
    page_invalidate(v, no);
    ni_forget(v, no);
    return r;
}

/* ======================================================================= */
/* $UpCase and names                                                        */
/* ======================================================================= */
uint16_t up_char(ntfs_vol_t *v, uint16_t ch)
{
    if (ch >= v->upcase_len) {
        return ch;
    }
    int32_t page = ch >> 8;
    int slot = -1;
    for (int i = 0; i < NTFS_UPCASE_PAGES; i++) {
        if (v->up[i].page == page) {
            v->up[i].tick = ++v->tick;
            return v->up[i].c[ch & 0xFF];
        }
        if (slot < 0 || v->up[i].tick < v->up[slot].tick)
            slot = i;
    }
    uint8_t raw[512];
    if (na_pread(&v->upcase, (uint64_t)page * 512, 512, raw) != 512) {
        return (ch >= 'a' && ch <= 'z') ? (uint16_t)(ch - 32) : ch;
    }
    for (int i = 0; i < 256; i++)
        v->up[slot].c[i] = rd16(raw + 2 * i);
    v->up[slot].page = page;
    v->up[slot].tick = ++v->tick;
    return v->up[slot].c[ch & 0xFF];
}

int name_collate(ntfs_vol_t *v, const uint16_t *a, uint32_t alen, const uint16_t *b, uint32_t blen, bool exact)
{
    /* a and b are little endian UTF-16 byte strings, passed as uint16_t*
     * for typing only; read them bytewise. */
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    uint32_t n = alen < blen ? alen : blen;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t x = up_char(v, rd16(pa + 2 * i)), y = up_char(v, rd16(pb + 2 * i));
        if (x != y)
            return x < y ? -1 : 1;
    }
    if (alen != blen)
        return alen < blen ? -1 : 1;
    if (!exact)
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t x = rd16(pa + 2 * i), y = rd16(pb + 2 * i);
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

/* UTF-8 -> little endian UTF-16 bytes in out (max units). Returns units. */
int utf8_to_utf16(const char *s, size_t slen, uint16_t *out16, uint32_t max)
{
    uint8_t *out = (uint8_t *)out16;
    const uint8_t *p = (const uint8_t *)s, *e = p + slen;
    uint32_t n = 0;
    while (p < e) {
        uint32_t c = *p, extra;
        if (c < 0x80) extra = 0;
        else if ((c & 0xE0) == 0xC0) { c &= 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { c &= 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { c &= 0x07; extra = 3; }
        else return -EINVAL;
        p++;
        if ((size_t)(e - p) < extra)
            return -EINVAL;
        for (uint32_t i = 0; i < extra; i++, p++) {
            if ((*p & 0xC0) != 0x80)
                return -EINVAL;
            c = (c << 6) | (*p & 0x3F);
        }
        if (c >= 0x10000) {
            if (c > 0x10FFFF)
                return -EINVAL;
            if (n + 2 > max)
                return -ENAMETOOLONG;
            c -= 0x10000;
            wr16(out + 2 * n++, (uint16_t)(0xD800 | (c >> 10)));
            wr16(out + 2 * n++, (uint16_t)(0xDC00 | (c & 0x3FF)));
        } else {
            if (n + 1 > max)
                return -ENAMETOOLONG;
            wr16(out + 2 * n++, (uint16_t)c);
        }
    }
    return (int)n;
}

int utf16_to_utf8(const uint16_t *u16, uint32_t n, char *out, size_t max)
{
    const uint8_t *u = (const uint8_t *)u16;
    size_t o = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = rd16(u + 2 * i);
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            uint32_t lo = rd16(u + 2 * (i + 1));
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (c >= 0xD800 && c <= 0xDFFF)
            c = 0xFFFD;
        char b[4];
        size_t k;
        if (c < 0x80) { b[0] = (char)c; k = 1; }
        else if (c < 0x800) { b[0] = (char)(0xC0 | (c >> 6)); b[1] = (char)(0x80 | (c & 0x3F)); k = 2; }
        else if (c < 0x10000) { b[0] = (char)(0xE0 | (c >> 12)); b[1] = (char)(0x80 | ((c >> 6) & 0x3F)); b[2] = (char)(0x80 | (c & 0x3F)); k = 3; }
        else { b[0] = (char)(0xF0 | (c >> 18)); b[1] = (char)(0x80 | ((c >> 12) & 0x3F)); b[2] = (char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (char)(0x80 | (c & 0x3F)); k = 4; }
        if (o + k + 1 > max)
            return -ENAMETOOLONG;
        memcpy(out + o, b, k);
        o += k;
    }
    out[o] = 0;
    return (int)o;
}
