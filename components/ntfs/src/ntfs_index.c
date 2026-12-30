/* Directory index ($I30) B+tree: lookup, iteration, insert, delete.
 *
 * Node layout as on disk: an entry with IEF_NODE carries the VCN of its
 * left child (keys smaller than the entry) in its last 8 bytes; the END
 * entry of an internal node points to keys larger than every entry. The
 * root lives in $INDEX_ROOT inside the directory record, other nodes are
 * 4 KiB INDX blocks of $INDEX_ALLOCATION, tracked by the $I30 $BITMAP. */
#include "ntfs_int.h"

static const uint16_t I30[4] = { '$', 'I', '3', '0' };
#define ROOT_RESERVE 96u   /* keep room in the record for $INDEX_ALLOCATION growth */
#define IB_ENTRIES   0x28u /* entries offset inside an INDX block header */

typedef struct {
    int64_t vcn;     /* -1 = root */
    uint32_t off;    /* offset (from INDEX_HEADER) of the entry we went through */
} ipath_t;

/* ---- entry helpers ------------------------------------------------------ */
static inline uint32_t ie_len(const uint8_t *e) { return rd16(e + IE_LEN); }
static inline bool ie_end(const uint8_t *e) { return rd16(e + IE_FLAGS) & IEF_END; }
static inline bool ie_node(const uint8_t *e) { return rd16(e + IE_FLAGS) & IEF_NODE; }
static inline int64_t ie_child(const uint8_t *e) { return (int64_t)rd64(e + ie_len(e) - 8); }
static inline void ie_set_child(uint8_t *e, int64_t vcn) { wr64(e + ie_len(e) - 8, (uint64_t)vcn); }
static inline uint8_t *ih_first(uint8_t *ih) { return ih + rd32(ih + IH_ENTRIES); }
static inline bool ih_internal(const uint8_t *ih) { return ih[IH_FLAGS] & 1; }

static int key_cmp(ntfs_index_t *ix, const uint8_t *e, const uint8_t *fn, bool exact)
{
    const uint8_t *k = e + IE_KEY;
    return name_collate(ix->vol, (const uint16_t *)(k + FN_NAME), k[FN_NLEN],
                        (const uint16_t *)(fn + FN_NAME), fn[FN_NLEN], exact);
}

/* Build an entry for key fn (no child). Returns its length. */
static uint32_t ie_build(uint8_t *e, const uint8_t *fn, uint32_t fnlen, uint64_t mref, bool node, int64_t child)
{
    uint32_t len = ALIGN8(0x10u + fnlen) + (node ? 8u : 0u);
    memset(e, 0, len);
    wr64(e + IE_MREF, mref);
    wr16(e + IE_LEN, (uint16_t)len);
    wr16(e + IE_KLEN, (uint16_t)fnlen);
    wr16(e + IE_FLAGS, node ? IEF_NODE : 0);
    memcpy(e + IE_KEY, fn, fnlen);
    if (node)
        ie_set_child(e, child);
    return len;
}

/* ---- node access -------------------------------------------------------- */
static uint32_t root_attr(ntfs_index_t *ix)
{
    return rec_find(ix->dir->rec, AT_INDEX_ROOT, I30, 4, -1, 0);
}

static uint8_t *root_ih(ntfs_index_t *ix)
{
    uint32_t off = root_attr(ix);
    return off ? rv_value(ix->dir->rec + off) + IR_HDR : NULL;
}

static int64_t vcn_page(ntfs_index_t *ix, int64_t vcn)
{
    return vcn * (int64_t)ix->vol->idx_vcn_size / (int64_t)NTFS_PAGE_SIZE;
}

/* Returns the INDEX_HEADER of node vcn; *pg is the cache page (NULL for root). */
static int node_get(ntfs_index_t *ix, int64_t vcn, uint8_t **ih, uint8_t **pg)
{
    *pg = NULL;
    if (vcn < 0) {
        *ih = root_ih(ix);
        return *ih ? 0 : -EIO;
    }
    if (!ix->has_ia)
        return -EIO;
    int err = 0;
    uint8_t *p = page_get(ix->vol, &ix->ia, vcn_page(ix, vcn), true, false, &err);
    if (!p)
        return err;
    if ((int64_t)rd64(p + 0x10) != vcn) {
        page_put(ix->vol, p);
        return -EIO;
    }
    *pg = p;
    *ih = p + IB_HDR;
    return 0;
}

static void node_put(ntfs_index_t *ix, uint8_t *pg)
{
    if (pg)
        page_put(ix->vol, pg);
}

static int node_store(ntfs_index_t *ix, uint8_t *pg)
{
    if (!pg)
        return ni_write(ix->dir);
    return page_write(ix->vol, &ix->ia, pg, 0, NTFS_PAGE_SIZE, true);
}

static bool node_has_entries(uint8_t *ih)
{
    return !ie_end(ih_first(ih));
}

/* Insert e at off if it fits. -ENOSPC when the node is full. */
static int node_ins_raw(ntfs_index_t *ix, int64_t vcn, uint32_t off, const uint8_t *e, uint32_t elen)
{
    if (vcn < 0) {
        uint8_t *rec = ix->dir->rec;
        uint32_t aoff = root_attr(ix);
        if (!aoff)
            return -EIO;
        if (rec_free_space(rec) < elen + ROOT_RESERVE)
            return -ENOSPC;
        uint32_t vlen = rd32(rec + aoff + AR_VLEN);
        int r = attr_resize_value(rec, aoff, vlen + elen);
        if (r)
            return r;
        uint8_t *ih = rv_value(rec + aoff) + IR_HDR;
        uint32_t len = rd32(ih + IH_LEN);
        memmove(ih + off + elen, ih + off, len - off);
        memcpy(ih + off, e, elen);
        wr32(ih + IH_LEN, len + elen);
        wr32(ih + IH_ALLOC, len + elen);
        return ni_write(ix->dir);
    }
    uint8_t *ih, *pg;
    int r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    uint32_t len = rd32(ih + IH_LEN);
    if (len + elen > rd32(ih + IH_ALLOC)) {
        node_put(ix, pg);
        return -ENOSPC;
    }
    memmove(ih + off + elen, ih + off, len - off);
    memcpy(ih + off, e, elen);
    wr32(ih + IH_LEN, len + elen);
    r = node_store(ix, pg);
    node_put(ix, pg);
    return r;
}

/* Remove the entry at off (no store for blocks if keep is set). */
static void ih_remove(uint8_t *ih, uint32_t off)
{
    uint32_t len = rd32(ih + IH_LEN), el = ie_len(ih + off);
    memmove(ih + off, ih + off + el, len - off - el);
    memset(ih + len - el, 0, el);
    wr32(ih + IH_LEN, len - el);
}

static int root_shrink_to_fit(ntfs_index_t *ix)
{
    uint8_t *rec = ix->dir->rec;
    uint32_t aoff = root_attr(ix);
    uint8_t *ih = rv_value(rec + aoff) + IR_HDR;
    uint32_t len = rd32(ih + IH_LEN);
    wr32(ih + IH_ALLOC, len);
    return attr_resize_value(rec, aoff, IR_HDR + len);
}

static int node_del_raw(ntfs_index_t *ix, int64_t vcn, uint32_t off)
{
    if (vcn < 0) {
        uint8_t *ih = root_ih(ix);
        if (!ih)
            return -EIO;
        ih_remove(ih, off);
        int r = root_shrink_to_fit(ix);
        return r ? r : ni_write(ix->dir);
    }
    uint8_t *ih, *pg;
    int r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    ih_remove(ih, off);
    r = node_store(ix, pg);
    node_put(ix, pg);
    return r;
}

/* ---- block allocation -------------------------------------------------- */
static int ensure_ia(ntfs_index_t *ix)
{
    if (ix->has_ia)
        return 0;
    uint8_t *rec = ix->dir->rec;
    uint8_t a[0x50];
    /* $INDEX_ALLOCATION $I30, non-resident, empty */
    memset(a, 0, sizeof(a));
    wr32(a + AH_TYPE, AT_INDEX_ALLOCATION);
    wr32(a + AH_LEN, 0x50);
    a[AH_NONRES] = 1;
    a[AH_NLEN] = 4;
    wr16(a + AH_NOFS, 0x40);
    wr64(a + AN_LVCN, 0);
    wr64(a + AN_HVCN, (uint64_t)-1);
    wr16(a + AN_MPOFS, 0x48);
    for (int i = 0; i < 4; i++)
        wr16(a + 0x40 + 2 * i, I30[i]);
    int r = rec_insert_attr(rec, a, 0x50, NULL);
    if (r)
        return r;
    /* $BITMAP $I30, resident, 8 bytes */
    memset(a, 0, sizeof(a));
    wr32(a + AH_TYPE, AT_BITMAP);
    wr32(a + AH_LEN, 0x28);
    a[AH_NLEN] = 4;
    wr16(a + AH_NOFS, 0x18);
    wr32(a + AR_VLEN, 8);
    wr16(a + AR_VOFS, 0x20);
    for (int i = 0; i < 4; i++)
        wr16(a + 0x18 + 2 * i, I30[i]);
    r = rec_insert_attr(rec, a, 0x28, NULL);
    if (r)
        return r;
    r = ni_write(ix->dir);
    if (r)
        return r;
    r = na_open(&ix->ia, ix->dir, AT_INDEX_ALLOCATION, I30, 4);
    if (!r)
        r = na_open(&ix->bm, ix->dir, AT_BITMAP, I30, 4);
    if (!r)
        ix->has_ia = true;
    return r;
}

static int block_alloc(ntfs_index_t *ix, int64_t *vcn)
{
    ntfs_vol_t *v = ix->vol;
    int r = ensure_ia(ix);
    if (r)
        return r;
    if ((r = na_refresh(&ix->ia)) || (r = na_refresh(&ix->bm)))
        return r;
    uint64_t nblocks = ix->ia.data_size / v->idx_size;
    int64_t bit = bmp_find_zero(v, &ix->bm, 0, nblocks);
    if (bit == -ENOSPC) {
        bit = (int64_t)nblocks;
        r = na_extend_zeroed(&ix->ia, (nblocks + 1) * v->idx_size);
        if (r)
            return r;
    } else if (bit < 0) {
        return (int)bit;
    }
    uint64_t need = ALIGN8(((uint64_t)bit + 1 + 7) / 8);
    if ((r = na_refresh(&ix->bm)))
        return r;
    if (ix->bm.data_size < need && (r = na_extend_zeroed(&ix->bm, need)))
        return r;
    r = bmp_set(v, &ix->bm, (uint64_t)bit, 1, true);
    if (r)
        return r;
    *vcn = bit * (int64_t)v->idx_size / (int64_t)v->idx_vcn_size;
    return 0;
}

static int block_free(ntfs_index_t *ix, int64_t vcn)
{
    uint64_t bit = (uint64_t)(vcn * (int64_t)ix->vol->idx_vcn_size / (int64_t)ix->vol->idx_size);
    return bmp_set(ix->vol, &ix->bm, bit, 1, false);
}

/* Write a fresh INDX block with the given entry bytes. */
static int block_write_new(ntfs_index_t *ix, int64_t vcn, const uint8_t *entries, uint32_t elen, bool internal)
{
    int err = 0;
    uint8_t *pg = page_get(ix->vol, &ix->ia, vcn_page(ix, vcn), false, true, &err);
    if (!pg)
        return err;
    memcpy(pg, "INDX", 4);
    wr16(pg + 4, 0x28);
    wr16(pg + 6, (uint16_t)(NTFS_PAGE_SIZE / 512 + 1));
    wr64(pg + 0x10, (uint64_t)vcn);
    uint8_t *ih = pg + IB_HDR;
    wr32(ih + IH_ENTRIES, IB_ENTRIES);
    wr32(ih + IH_LEN, IB_ENTRIES + elen);
    wr32(ih + IH_ALLOC, NTFS_PAGE_SIZE - IB_HDR);
    ih[IH_FLAGS] = internal ? 1 : 0;
    memcpy(ih + IB_ENTRIES, entries, elen);
    int r = node_store(ix, pg);
    node_put(ix, pg);
    return r;
}

/* Move all root entries into a new block; the root keeps an END entry
 * pointing to it. */
static int root_reparent(ntfs_index_t *ix, int64_t *newvcn)
{
    uint8_t *ih = root_ih(ix);
    if (!ih)
        return -EIO;
    uint32_t eoff = rd32(ih + IH_ENTRIES), len = rd32(ih + IH_LEN);
    bool internal = ih_internal(ih);
    uint32_t n = len - eoff;
    uint8_t *tmp = malloc(n);
    if (!tmp)
        return -ENOMEM;
    memcpy(tmp, ih + eoff, n);

    /* root := END(child) */
    uint8_t *rec = ix->dir->rec;
    uint32_t aoff = root_attr(ix);
    int r = attr_resize_value(rec, aoff, IR_HDR + eoff + 0x18);
    if (!r) {
        ih = rv_value(rec + aoff) + IR_HDR;
        uint8_t *e = ih + eoff;
        memset(e, 0, 0x18);
        wr16(e + IE_LEN, 0x18);
        wr16(e + IE_FLAGS, IEF_END | IEF_NODE);
        wr32(ih + IH_LEN, eoff + 0x18);
        wr32(ih + IH_ALLOC, eoff + 0x18);
        ih[IH_FLAGS] = 1;
        r = ensure_ia(ix);
    }
    int64_t vcn = 0;
    if (!r)
        r = block_alloc(ix, &vcn);
    if (!r)
        r = block_write_new(ix, vcn, tmp, n, internal);
    if (!r) {
        ih = root_ih(ix);
        ie_set_child(ih + rd32(ih + IH_ENTRIES), vcn);
        r = ni_write(ix->dir);
    }
    free(tmp);
    *newvcn = vcn;
    return r;
}

/* ---- public: open / lookup / iterate ------------------------------------ */
int idx_open(ntfs_index_t *ix, ntfs_inode_t *dir)
{
    memset(ix, 0, sizeof(*ix));
    ix->vol = dir->vol;
    ix->dir = dir;
    if (!root_attr(ix))
        return -ENOTDIR;
    if (na_open(&ix->ia, dir, AT_INDEX_ALLOCATION, I30, 4) == 0) {
        int r = na_open(&ix->bm, dir, AT_BITMAP, I30, 4);
        if (r) {
            na_close(&ix->ia);
            return r;
        }
        ix->has_ia = true;
    }
    return 0;
}

void idx_close(ntfs_index_t *ix)
{
    if (ix->has_ia) {
        na_close(&ix->ia);
        na_close(&ix->bm);
    }
    ix->has_ia = false;
}

static int copy_entry(const uint8_t *e, uint64_t *mref, uint8_t *fn)
{
    uint32_t kl = rd16(e + IE_KLEN);
    if (kl < FN_NAME || kl > NTFS_FN_MAX)
        return -EIO;
    if (mref)
        *mref = rd64(e + IE_MREF);
    if (fn)
        memcpy(fn, e + IE_KEY, kl);
    return 0;
}

static int idx_lookup_impl(ntfs_index_t *ix, const uint16_t *name, uint32_t nlen, uint64_t *mref, uint8_t *fn, uint8_t *scratch)
{
    uint8_t *key = scratch;
    memset(key, 0, FN_NAME);
    key[FN_NLEN] = (uint8_t)nlen;
    memcpy(key + FN_NAME, name, 2u * nlen);
    int64_t vcn = -1;
    for (int depth = 0; depth < NTFS_MAX_DEPTH; depth++) {
        uint8_t *ih, *pg;
        int r = node_get(ix, vcn, &ih, &pg);
        if (r)
            return r;
        uint8_t *e = ih_first(ih), *end = ih + rd32(ih + IH_LEN);
        for (; e < end && !ie_end(e); e += ie_len(e)) {
            if (ie_len(e) < 0x10) {
                node_put(ix, pg);
                return -EIO;
            }
            int c = key_cmp(ix, e, key, false);
            if (c == 0) {
                r = copy_entry(e, mref, fn);
                node_put(ix, pg);
                return r;
            }
            if (c > 0)
                break;
        }
        if (e >= end || !ie_node(e)) {
            node_put(ix, pg);
            return -ENOENT;
        }
        vcn = ie_child(e);
        node_put(ix, pg);
    }
    return -EIO;
}

int idx_lookup(ntfs_index_t *ix, const uint16_t *name, uint32_t nlen, uint64_t *mref, uint8_t *fn)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = idx_lookup_impl(ix, name, nlen, mref, fn, scratch);
    free(scratch);
    return r_;
}

int idx_next(ntfs_index_t *ix, const uint8_t *after, uint64_t *mref, uint8_t *fn)
{
    bool have = false;
    int64_t vcn = -1;
    for (int depth = 0; depth < NTFS_MAX_DEPTH; depth++) {
        uint8_t *ih, *pg;
        int r = node_get(ix, vcn, &ih, &pg);
        if (r)
            return r;
        uint8_t *e = ih_first(ih), *end = ih + rd32(ih + IH_LEN);
        for (; e < end && !ie_end(e); e += ie_len(e)) {
            if (ie_len(e) < 0x10) {
                node_put(ix, pg);
                return -EIO;
            }
            if (!after || key_cmp(ix, e, after, true) > 0) {
                r = copy_entry(e, mref, fn);
                if (r) {
                    node_put(ix, pg);
                    return r;
                }
                have = true;
                break;
            }
        }
        if (e >= end || !ie_node(e)) {
            node_put(ix, pg);
            return have ? 1 : 0;
        }
        vcn = ie_child(e);
        node_put(ix, pg);
    }
    return -EIO;
}

static int idx_is_empty_impl(ntfs_index_t *ix, uint8_t *scratch)
{
    uint8_t *fn = scratch;
    int r = idx_next(ix, NULL, NULL, fn);
    return r < 0 ? r : !r;
}

int idx_is_empty(ntfs_index_t *ix)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = idx_is_empty_impl(ix, scratch);
    free(scratch);
    return r_;
}

/* ---- insert ------------------------------------------------------------- */

/* Insert entry e at (path[d].vcn, off); splits upwards as needed.
 * path[0..d-1] lead to the node. */
static int node_insert(ntfs_index_t *ix, ipath_t *path, int d, int64_t vcn, uint32_t off, const uint8_t *e_in, uint32_t elen)
{
    uint8_t *e = malloc(2 * NTFS_FN_MAX + 64);
    uint8_t *tmp = malloc(NTFS_PAGE_SIZE + NTFS_FN_MAX + 64);
    int r = 0;
    if (!e || !tmp) {
        free(e);
        free(tmp);
        return -ENOMEM;
    }
    memcpy(e, e_in, elen);
    for (int guard = 0; guard < 2 * NTFS_MAX_DEPTH; guard++) {
        r = node_ins_raw(ix, vcn, off, e, elen);
        if (r != -ENOSPC)
            break;
        if (vcn < 0) {
            /* root full: push its entries down one level and retry there */
            uint8_t *ih = root_ih(ix);
            uint32_t reoff = rd32(ih + IH_ENTRIES);
            int64_t b;
            r = root_reparent(ix, &b);
            if (r)
                break;
            if (d + 1 >= NTFS_MAX_DEPTH) {
                r = -EIO;
                break;
            }
            ih = root_ih(ix);
            path[0].vcn = -1;
            path[0].off = rd32(ih + IH_ENTRIES);
            d = 1;
            off = off - reoff + IB_ENTRIES;
            vcn = b;
            continue;
        }
        /* split block vcn */
        uint8_t *ih, *pg;
        r = node_get(ix, vcn, &ih, &pg);
        if (r)
            break;
        bool internal = ih_internal(ih);
        uint32_t eoff = rd32(ih + IH_ENTRIES), len = rd32(ih + IH_LEN);
        /* tmp := entries (without END) with e inserted at off */
        uint8_t *endp = ih_first(ih);
        while (!ie_end(endp))
            endp += ie_len(endp);
        uint32_t end_off = (uint32_t)(endp - ih);
        uint8_t endent[0x18];
        memcpy(endent, endp, ie_len(endp));
        uint32_t n1 = off - eoff, n2 = end_off - off;
        memcpy(tmp, ih + eoff, n1);
        memcpy(tmp + n1, e, elen);
        memcpy(tmp + n1 + elen, ih + off, n2);
        uint32_t total = n1 + elen + n2;
        (void)len;
        /* median by bytes */
        uint32_t p = 0, mid = 0;
        while (p < total) {
            uint32_t l = ie_len(tmp + p);
            if (p + l / 2 >= total / 2 && p > 0) {
                mid = p;
                break;
            }
            p += l;
        }
        if (mid == 0 || mid >= total) {
            node_put(ix, pg);
            r = -EIO;
            break;
        }
        uint8_t *m = tmp + mid;
        uint32_t mlen = ie_len(m);
        int64_t nb;
        r = block_alloc(ix, &nb);
        if (r) {
            node_put(ix, pg);
            break;
        }
        /* left block: tmp[0..mid) + END (child = m's child if internal) */
        uint8_t *left = malloc(mid + 0x18);
        if (!left) {
            node_put(ix, pg);
            r = -ENOMEM;
            break;
        }
        memcpy(left, tmp, mid);
        uint8_t *le = left + mid;
        memset(le, 0, 0x18);
        if (internal) {
            wr16(le + IE_LEN, 0x18);
            wr16(le + IE_FLAGS, IEF_END | IEF_NODE);
            ie_set_child(le, ie_child(m));
        } else {
            wr16(le + IE_LEN, 0x10);
            wr16(le + IE_FLAGS, IEF_END);
        }
        r = block_write_new(ix, nb, left, mid + ie_len(le), internal);
        free(left);
        if (r) {
            node_put(ix, pg);
            break;
        }
        /* this block keeps tmp[mid+mlen..] + END */
        uint32_t rlen = total - mid - mlen;
        memmove(ih + eoff, tmp + mid + mlen, rlen);
        memcpy(ih + eoff + rlen, endent, ie_len(endent));
        uint32_t newlen = eoff + rlen + ie_len(endent);
        memset(ih + newlen, 0, rd32(ih + IH_ALLOC) - newlen);
        wr32(ih + IH_LEN, newlen);
        r = node_store(ix, pg);
        node_put(ix, pg);
        if (r)
            break;
        /* median goes up, pointing to the new left block */
        uint64_t mref = rd64(m + IE_MREF);
        uint32_t kl = rd16(m + IE_KLEN);
        elen = ie_build(e, m + IE_KEY, kl, mref, true, nb);
        if (d == 0) {
            r = -EIO;
            break;
        }
        d--;
        vcn = path[d].vcn;
        off = path[d].off;
    }
    free(e);
    free(tmp);
    return r;
}

static int idx_insert_impl(ntfs_index_t *ix, const uint8_t *fn, uint32_t fnlen, uint64_t mref, uint8_t *scratch)
{
    if (ix->vol->ro)
        return -EROFS;
    ipath_t path[NTFS_MAX_DEPTH];
    int64_t vcn = -1;
    for (int d = 0; d < NTFS_MAX_DEPTH; d++) {
        uint8_t *ih, *pg;
        int r = node_get(ix, vcn, &ih, &pg);
        if (r)
            return r;
        uint8_t *e = ih_first(ih), *end = ih + rd32(ih + IH_LEN);
        for (; e < end && !ie_end(e); e += ie_len(e)) {
            int c = key_cmp(ix, e, fn, false);
            if (c == 0) {
                node_put(ix, pg);
                return -EEXIST;
            }
            if (c > 0)
                break;
        }
        if (e >= end) {
            node_put(ix, pg);
            return -EIO;
        }
        uint32_t off = (uint32_t)(e - ih);
        bool node = ie_node(e);
        int64_t child = node ? ie_child(e) : 0;
        node_put(ix, pg);
        if (!node) {
            uint8_t *ent = scratch;
            uint32_t elen = ie_build(ent, fn, fnlen, mref, false, 0);
            return node_insert(ix, path, d, vcn, off, ent, elen);
        }
        path[d].vcn = vcn;
        path[d].off = off;
        vcn = child;
    }
    return -EIO;
}

int idx_insert(ntfs_index_t *ix, const uint8_t *fn, uint32_t fnlen, uint64_t mref)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX + 0x20);
    if (!scratch)
        return -ENOMEM;
    int r_ = idx_insert_impl(ix, fn, fnlen, mref, scratch);
    free(scratch);
    return r_;
}

/* ---- delete ------------------------------------------------------------- */

static int root_make_leaf(ntfs_index_t *ix)
{
    uint8_t *rec = ix->dir->rec;
    uint32_t aoff = root_attr(ix);
    uint8_t *ih = rv_value(rec + aoff) + IR_HDR;
    uint32_t eoff = rd32(ih + IH_ENTRIES);
    uint8_t *e = ih + eoff;
    memset(e, 0, 0x10);
    wr16(e + IE_LEN, 0x10);
    wr16(e + IE_FLAGS, IEF_END);
    wr32(ih + IH_LEN, eoff + 0x10);
    ih[IH_FLAGS] = 0;
    int r = root_shrink_to_fit(ix);
    if (r)
        return r;
    /* no blocks left: drop $INDEX_ALLOCATION and $BITMAP */
    if (ix->has_ia) {
        bool any = false;
        uint8_t buf[64];
        r = na_refresh(&ix->bm);
        for (uint64_t pos = 0; !r && pos < ix->bm.data_size && !any; pos += sizeof(buf)) {
            int64_t n = na_pread(&ix->bm, pos, sizeof(buf), buf);
            if (n < 0)
                r = (int)n;
            for (int64_t i = 0; i < n; i++)
                if (buf[i])
                    any = true;
        }
        if (!r && !any && !ix->ia.multi_extent && !ix->bm.multi_extent) {
            for (int k = 0; k < 2; k++) {
                uint32_t type = k ? AT_BITMAP : AT_INDEX_ALLOCATION;
                uint32_t off = rec_find(rec, type, I30, 4, -1, 0);
                if (!off)
                    continue;
                uint8_t *a = rec + off;
                if (a[AH_NONRES]) {
                    ntfs_rl_t rl = { 0 };
                    if (!rl_decode(a + rd16(a + AN_MPOFS), rd32(a + AH_LEN) - rd16(a + AN_MPOFS), 0, &rl))
                        for (size_t i = 0; i < rl.n; i++)
                            if (rl.r[i].lcn >= 0)
                                cl_free(ix->vol, rl.r[i].lcn, rl.r[i].len);
                    rl_free(&rl);
                }
                rec_remove_attr(rec, off);
            }
            idx_close(ix);
            page_invalidate(ix->vol, ix->dir->mft_no);
        }
    }
    return ni_write(ix->dir);
}

/* Replace the child pointer of the entry at (vcn, off). */
static int set_child(ntfs_index_t *ix, int64_t vcn, uint32_t off, int64_t child)
{
    uint8_t *ih, *pg;
    int r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    ie_set_child(ih + off, child);
    r = node_store(ix, pg);
    node_put(ix, pg);
    return r;
}

/* Remove entry off from leaf `vcn` (path[0..d-1] lead to it) and repair the
 * tree when the leaf becomes empty. */
static int leaf_remove_impl(ntfs_index_t *ix, ipath_t *path, int d, int64_t vcn, uint32_t off, uint8_t *scratch)
{
    int r = node_del_raw(ix, vcn, off);
    if (r || vcn < 0)
        return r;
    uint8_t *ih, *pg;
    r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    bool empty = !node_has_entries(ih);
    node_put(ix, pg);
    if (!empty)
        return 0;

    uint8_t *key = scratch;
    uint64_t kref = 0;
    uint32_t klen = 0;
    for (;;) {
        /* vcn is an empty non-root node: drop it */
        r = block_free(ix, vcn);
        if (r)
            return r;
        if (d == 0)
            return -EIO;
        d--;
        int64_t pv = path[d].vcn;
        uint32_t po = path[d].off;
        r = node_get(ix, pv, &ih, &pg);
        if (r)
            return r;
        uint8_t *pe = ih + po;
        if (!ie_end(pe)) {
            /* take the parent entry out; reinsert its key below */
            kref = rd64(pe + IE_MREF);
            klen = rd16(pe + IE_KLEN);
            memcpy(key, pe + IE_KEY, klen);
            ih_remove(ih, po);
        } else if (node_has_entries(ih)) {
            /* END pointed to the empty node: last entry's child takes over */
            uint8_t *q = ih_first(ih), *prev = NULL;
            while (!ie_end(q)) {
                prev = q;
                q += ie_len(q);
            }
            int64_t cq = ie_child(prev);
            kref = rd64(prev + IE_MREF);
            klen = rd16(prev + IE_KLEN);
            memcpy(key, prev + IE_KEY, klen);
            uint32_t qoff = (uint32_t)(prev - ih);
            ih_remove(ih, qoff);
            uint8_t *endp = ih_first(ih);
            while (!ie_end(endp))
                endp += ie_len(endp);
            ie_set_child(endp, cq);
        } else {
            /* parent has nothing left either */
            node_put(ix, pg);
            if (pv < 0)
                return root_make_leaf(ix);
            vcn = pv;
            continue;
        }
        bool p_empty = !node_has_entries(ih);
        if (pv >= 0 && p_empty) {
            /* collapse: grandparent points straight to the only child */
            int64_t only = ie_child(ih_first(ih));
            node_put(ix, pg);
            r = block_free(ix, pv);
            if (!r)
                r = set_child(ix, path[d - 1].vcn, path[d - 1].off, only);
        } else if (pv < 0) {
            r = root_shrink_to_fit(ix);
            if (!r)
                r = ni_write(ix->dir);
        } else {
            r = node_store(ix, pg);
            node_put(ix, pg);
        }
        if (r)
            return r;
        return idx_insert(ix, key, klen, kref);
    }
}

static int leaf_remove(ntfs_index_t *ix, ipath_t *path, int d, int64_t vcn, uint32_t off)
{
    uint8_t *scratch = malloc(NTFS_FN_MAX);
    if (!scratch)
        return -ENOMEM;
    int r_ = leaf_remove_impl(ix, path, d, vcn, off, scratch);
    free(scratch);
    return r_;
}

/* Find the exact key; fills path. Returns 0 and (*vcn,*off) of the entry. */
static int find_exact(ntfs_index_t *ix, const uint8_t *fn, ipath_t *path, int *dout, int64_t *vcn_out, uint32_t *off_out)
{
    int64_t vcn = -1;
    for (int d = 0; d < NTFS_MAX_DEPTH; d++) {
        uint8_t *ih, *pg;
        int r = node_get(ix, vcn, &ih, &pg);
        if (r)
            return r;
        uint8_t *e = ih_first(ih), *end = ih + rd32(ih + IH_LEN);
        for (; e < end && !ie_end(e); e += ie_len(e)) {
            int c = key_cmp(ix, e, fn, true);
            if (c == 0) {
                *dout = d;
                *vcn_out = vcn;
                *off_out = (uint32_t)(e - ih);
                node_put(ix, pg);
                return 0;
            }
            if (c > 0)
                break;
        }
        if (e >= end || !ie_node(e)) {
            node_put(ix, pg);
            return -ENOENT;
        }
        path[d].vcn = vcn;
        path[d].off = (uint32_t)(e - ih);
        vcn = ie_child(e);
        node_put(ix, pg);
    }
    return -EIO;
}

/* From the entry at (vcn, off) descend into its child and follow END
 * entries down to the rightmost leaf. */
static int descend_rightmost(ntfs_index_t *ix, ipath_t *path, int *d, int64_t vcn, uint32_t off, int64_t *leaf, uint32_t *loff)
{
    for (int guard = 0; guard < NTFS_MAX_DEPTH; guard++) {
        uint8_t *ih, *pg;
        int r = node_get(ix, vcn, &ih, &pg);
        if (r)
            return r;
        uint8_t *e = ih + off;
        if (!ie_node(e)) {
            node_put(ix, pg);
            return -EIO;
        }
        int64_t child = ie_child(e);
        node_put(ix, pg);
        if (*d >= NTFS_MAX_DEPTH)
            return -EIO;
        path[*d].vcn = vcn;
        path[*d].off = off;
        (*d)++;
        r = node_get(ix, child, &ih, &pg);
        if (r)
            return r;
        uint8_t *q = ih_first(ih), *prev = NULL;
        while (!ie_end(q)) {
            prev = q;
            q += ie_len(q);
        }
        bool internal = ie_node(q);
        uint32_t qoff = (uint32_t)(q - ih), poff = prev ? (uint32_t)(prev - ih) : 0;
        node_put(ix, pg);
        if (!internal) {
            if (!prev)
                return -EIO;
            *leaf = child;
            *loff = poff;
            return 0;
        }
        vcn = child;
        off = qoff;
    }
    return -EIO;
}

static int idx_delete_impl(ntfs_index_t *ix, const uint8_t *fn, uint8_t *scratch)
{
    if (ix->vol->ro)
        return -EROFS;
    ipath_t path[NTFS_MAX_DEPTH];
    int d;
    int64_t vcn;
    uint32_t off;
    int r = find_exact(ix, fn, path, &d, &vcn, &off);
    if (r)
        return r;
    uint8_t *ih, *pg;
    r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    bool internal = ie_node(ih + off);
    int64_t child = internal ? ie_child(ih + off) : 0;
    node_put(ix, pg);
    if (!internal)
        return leaf_remove(ix, path, d, vcn, off);

    /* internal: replace with the predecessor, then delete that from its leaf */
    int d2 = d;
    int64_t leaf;
    uint32_t loff;
    r = descend_rightmost(ix, path, &d2, vcn, off, &leaf, &loff);
    if (r)
        return r;
    uint8_t *s = scratch;
    uint64_t sref;
    uint32_t sklen;
    r = node_get(ix, leaf, &ih, &pg);
    if (r)
        return r;
    sref = rd64(ih + loff + IE_MREF);
    sklen = rd16(ih + loff + IE_KLEN);
    uint8_t *skey = scratch + NTFS_FN_MAX + 0x20;
    memcpy(skey, ih + loff + IE_KEY, sklen);
    node_put(ix, pg);

    r = node_del_raw(ix, vcn, off);
    if (r)
        return r;
    uint32_t slen = ie_build(s, skey, sklen, sref, true, child);
    r = node_insert(ix, path, d, vcn, off, s, slen);
    if (r)
        return r;

    /* locate the predecessor's original copy again (paths may have changed) */
    r = find_exact(ix, skey, path, &d, &vcn, &off);
    if (r)
        return r;
    d2 = d;
    r = descend_rightmost(ix, path, &d2, vcn, off, &leaf, &loff);
    if (r)
        return r;
    return leaf_remove(ix, path, d2, leaf, loff);
}

int idx_delete(ntfs_index_t *ix, const uint8_t *fn)
{
    uint8_t *scratch = malloc(2 * NTFS_FN_MAX + 0x20);
    if (!scratch)
        return -ENOMEM;
    int r_ = idx_delete_impl(ix, fn, scratch);
    free(scratch);
    return r_;
}

int idx_update(ntfs_index_t *ix, const uint8_t *fn, uint32_t fnlen)
{
    ipath_t path[NTFS_MAX_DEPTH];
    int d;
    int64_t vcn;
    uint32_t off;
    int r = find_exact(ix, fn, path, &d, &vcn, &off);
    if (r)
        return r;
    uint8_t *ih, *pg;
    r = node_get(ix, vcn, &ih, &pg);
    if (r)
        return r;
    uint8_t *e = ih + off;
    if (rd16(e + IE_KLEN) != fnlen) {
        node_put(ix, pg);
        return -EIO;
    }
    /* keep the parent reference stored in the entry key */
    memcpy(e + IE_KEY + 8, fn + 8, fnlen - 8);
    r = node_store(ix, pg);
    node_put(ix, pg);
    return r;
}

int idx_compact_root(ntfs_index_t *ix)
{
    uint8_t *ih = root_ih(ix);
    if (!ih)
        return -EIO;
    if (!node_has_entries(ih))
        return 0;
    int64_t b;
    return root_reparent(ix, &b);
}
