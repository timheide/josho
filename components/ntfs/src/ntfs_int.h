/* Internal definitions of the NTFS driver. */
#ifndef NTFS_INT_H
#define NTFS_INT_H

#include "ntfs.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifndef ENOTSUP
#define ENOTSUP EOPNOTSUPP
#endif

/* ---- tunables -------------------------------------------------------- */
#define NTFS_PAGE_SIZE      4096u  /* metadata cache page = index block size */
#define NTFS_CACHE_PAGES    6      /* 24 KiB */
#define NTFS_INODE_KEEP     6      /* unreferenced inodes kept cached */
#define NTFS_UPCASE_PAGES   4      /* 4 x 256 chars */
#define NTFS_MAX_DEPTH      16     /* index B+tree depth limit */
#define NTFS_FIRST_USER_MFT 24
#define NTFS_MAX_NAME       255

/* ---- little endian access (no unaligned word loads on Xtensa) -------- */
static inline uint16_t rd16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | (b[1] << 8)); }
static inline uint32_t rd32(const void *p) { const uint8_t *b = p; return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }
static inline uint64_t rd64(const void *p) { const uint8_t *b = p; return (uint64_t)rd32(b) | ((uint64_t)rd32(b + 4) << 32); }
static inline void wr16(void *p, uint16_t v) { uint8_t *b = p; b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static inline void wr32(void *p, uint32_t v) { uint8_t *b = p; for (int i = 0; i < 4; i++) b[i] = (uint8_t)(v >> (8 * i)); }
static inline void wr64(void *p, uint64_t v) { uint8_t *b = p; for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i)); }
#define ALIGN8(x) (((x) + 7u) & ~7u)

/* ---- on-disk constants ---------------------------------------------- */
#define AT_STANDARD_INFORMATION 0x10u
#define AT_ATTRIBUTE_LIST       0x20u
#define AT_FILE_NAME            0x30u
#define AT_VOLUME_INFORMATION   0x70u
#define AT_DATA                 0x80u
#define AT_INDEX_ROOT           0x90u
#define AT_INDEX_ALLOCATION     0xA0u
#define AT_BITMAP               0xB0u
#define AT_REPARSE_POINT        0xC0u
#define AT_END                  0xFFFFFFFFu

#define AF_COMPRESSED 0x0001u
#define AF_ENCRYPTED  0x4000u
#define AF_SPARSE     0x8000u

#define MFT_REC_IN_USE 0x0001u
#define MFT_REC_IS_DIR 0x0002u

#define FA_READONLY   0x0001u
#define FA_ARCHIVE    0x0020u
#define FA_SPARSE     0x0200u
#define FA_REPARSE    0x0400u
#define FA_COMPRESSED 0x0800u
#define FA_ENCRYPTED  0x4000u
#define FA_DUP_DIR    0x10000000u

#define FN_POSIX 0
#define FN_WIN32 1
#define FN_DOS   2
#define FN_WIN32_DOS 3

/* MFT record header */
#define MR_USA_OFS     0x04
#define MR_USA_CNT     0x06
#define MR_LSN         0x08
#define MR_SEQ         0x10
#define MR_LINKS       0x12
#define MR_ATTR_OFS    0x14
#define MR_FLAGS       0x16
#define MR_USED        0x18
#define MR_ALLOC       0x1C
#define MR_BASE        0x20
#define MR_NEXT_INST   0x28
#define MR_RECNO       0x2C

/* attribute header */
#define AH_TYPE   0x00
#define AH_LEN    0x04
#define AH_NONRES 0x08
#define AH_NLEN   0x09
#define AH_NOFS   0x0A
#define AH_FLAGS  0x0C
#define AH_INST   0x0E
#define AR_VLEN   0x10
#define AR_VOFS   0x14
#define AR_RFLAGS 0x16
#define AN_LVCN   0x10
#define AN_HVCN   0x18
#define AN_MPOFS  0x20
#define AN_CU     0x22
#define AN_ALLOC  0x28
#define AN_DSIZE  0x30
#define AN_ISIZE  0x38
#define AN_CSIZE  0x40

/* FILE_NAME value */
#define FN_PARENT  0x00
#define FN_CTIME   0x08
#define FN_MTIME   0x10
#define FN_CHTIME  0x18
#define FN_ATIME   0x20
#define FN_ALLOC   0x28
#define FN_DSIZE   0x30
#define FN_FATTR   0x38
#define FN_REPARSE 0x3C
#define FN_NLEN    0x40
#define FN_NTYPE   0x41
#define FN_NAME    0x42

/* STANDARD_INFORMATION value */
#define SI_CTIME  0x00
#define SI_MTIME  0x08
#define SI_CHTIME 0x10
#define SI_ATIME  0x18
#define SI_FATTR  0x20
#define SI_SECID  0x34

/* index */
#define IH_ENTRIES 0x00
#define IH_LEN     0x04
#define IH_ALLOC   0x08
#define IH_FLAGS   0x0C
#define IE_MREF    0x00
#define IE_LEN     0x08
#define IE_KLEN    0x0A
#define IE_FLAGS   0x0C
#define IE_KEY     0x10
#define IEF_NODE   0x01
#define IEF_END    0x02
#define IR_HDR     0x10   /* INDEX_HEADER inside INDEX_ROOT value */
#define IB_HDR     0x18   /* INDEX_HEADER inside INDX block */

#define MREF_NO(r)  ((r) & 0x0000FFFFFFFFFFFFull)
#define MREF_SEQ(r) ((uint16_t)((r) >> 48))
#define MK_MREF(no, seq) ((uint64_t)(no) | ((uint64_t)(seq) << 48))

/* ---- runlists -------------------------------------------------------- */
typedef struct {
    int64_t vcn;
    int64_t lcn;   /* -1 = sparse */
    int64_t len;
} ntfs_run_t;

typedef struct {
    ntfs_run_t *r;
    size_t n, cap;
} ntfs_rl_t;

/* ---- inodes ---------------------------------------------------------- */
typedef struct ntfs_inode {
    struct ntfs_inode *next;
    ntfs_vol_t *vol;
    uint64_t mft_no;
    uint32_t gen;        /* bumped on every change of the record set */
    uint32_t tick;
    int refs;
    bool pinned;
    uint8_t *rec;        /* base record, fixups removed */
} ntfs_inode_t;

/* Location of one attribute (extent) inside base or extension record. */
typedef struct {
    ntfs_inode_t *ni;
    uint8_t *rec;        /* ni->rec or ext */
    uint64_t rec_no;
    uint8_t *ext;        /* owned buffer for an extension record */
    uint32_t off;        /* attribute offset in rec */
} ntfs_actx_t;

/* An opened attribute (cached size info + mapping of one extent). */
typedef struct {
    ntfs_inode_t *ni;
    uint32_t type;
    uint16_t name[8];
    uint8_t nlen;
    uint32_t gen;
    bool resident;
    bool multi_extent;
    uint16_t flags;
    uint64_t data_size, init_size, alloc_size;
    ntfs_rl_t rl;        /* runs of the extent [rl_lo, rl_hi] */
    int64_t rl_lo, rl_hi;
    bool rl_valid;
} ntfs_attr_t;

/* ---- metadata page cache -------------------------------------------- */
typedef struct {
    uint64_t mft_no;
    uint32_t type;
    int64_t page;
    uint32_t tick;
    int pins;
    bool valid;
    uint8_t *data;
} ntfs_page_t;

struct ntfs_vol {
    ntfs_blockdev_t bd;
    uint32_t sector_size;
    uint32_t spc;              /* sectors per cluster */
    uint32_t cluster_size;
    uint32_t rec_size;
    uint32_t idx_size;
    uint32_t idx_vcn_size;     /* bytes per index VCN */
    uint64_t nr_clusters;
    uint64_t mft_lcn, mftmirr_lcn;
    uint32_t mftmirr_recs;
    uint8_t major, minor;
    bool ro;
    uint16_t vol_flags;
    bool dirty_set;            /* we set the dirty flag and may clear it */
    bool keep_dirty;           /* an operation failed half way: leave it set */
    bool was_dirty;            /* the flag was already set at mount */
    uint32_t writers;          /* files open for writing */
    uint8_t ro_reason;         /* ntfs_ro_reason_t */

    ntfs_rl_t mft_rl;          /* complete $MFT/$DATA mapping */
    uint64_t mft_records;      /* records covered by $MFT data size */

    uint64_t free_clusters;
    int64_t alloc_hint;
    uint64_t mft_hint;

    ntfs_inode_t *inodes;
    uint32_t tick;
    ntfs_inode_t *mft_ni, *bitmap_ni, *upcase_ni;
    ntfs_attr_t mftbmp;        /* $MFT/$BITMAP */
    ntfs_attr_t clbmp;         /* $Bitmap/$DATA */
    ntfs_attr_t upcase;        /* $UpCase/$DATA */
    uint32_t upcase_len;

    struct { int32_t page; uint32_t tick; uint16_t c[256]; } up[NTFS_UPCASE_PAGES];
    ntfs_page_t pages[NTFS_CACHE_PAGES];
    uint8_t *secbuf;           /* one sector scratch */
    int open_files;
};

/* ---- core (ntfs_core.c) ---------------------------------------------- */
int64_t ntfs_now(void);
int64_t ntfs_to_unix(int64_t t);
int64_t ntfs_from_unix(int64_t t);

int dev_read(ntfs_vol_t *v, uint64_t byte_off, uint32_t len, void *buf);
int dev_write(ntfs_vol_t *v, uint64_t byte_off, uint32_t len, const void *buf);

int fixup_remove(uint8_t *buf, uint32_t size, uint32_t sector);
void fixup_apply(uint8_t *buf, uint32_t size, uint32_t sector);

void rl_free(ntfs_rl_t *rl);
int rl_push(ntfs_rl_t *rl, int64_t vcn, int64_t lcn, int64_t len);
int rl_decode(const uint8_t *mp, uint32_t maxlen, int64_t vcn, ntfs_rl_t *rl);
uint32_t rl_encoded_size(const ntfs_rl_t *rl, size_t from);
int rl_encode(const ntfs_rl_t *rl, size_t from, uint8_t *dst, uint32_t dstlen);
int64_t rl_vcn_end(const ntfs_rl_t *rl);
int rl_map(const ntfs_rl_t *rl, int64_t vcn, int64_t *lcn, int64_t *count);

int mft_read(ntfs_vol_t *v, uint64_t no, uint8_t *buf);
int mft_write(ntfs_vol_t *v, uint64_t no, uint8_t *buf);

ntfs_inode_t *ni_get(ntfs_vol_t *v, uint64_t no, int *err);
void ni_put(ntfs_inode_t *ni);
int ni_write(ntfs_inode_t *ni);
void ni_drop_all(ntfs_vol_t *v);
ntfs_inode_t *ni_find_loaded(ntfs_vol_t *v, uint64_t no);

/* record level attribute helpers */
uint32_t rec_find(const uint8_t *rec, uint32_t type, const uint16_t *name, uint8_t nlen, int64_t lvcn, uint32_t start);
int rec_resize_attr(uint8_t *rec, uint32_t off, uint32_t new_len);
int rec_insert_attr(uint8_t *rec, const uint8_t *attr, uint32_t len, uint32_t *off_out);
void rec_remove_attr(uint8_t *rec, uint32_t off);
uint32_t rec_free_space(const uint8_t *rec);
int attr_resize_value(uint8_t *rec, uint32_t off, uint32_t new_vlen);
static inline uint8_t *rv_value(uint8_t *a) { return a + rd16(a + AR_VOFS); }

int alist_load(ntfs_inode_t *ni, uint8_t **buf, uint32_t *len);
int actx_find(ntfs_inode_t *ni, uint32_t type, const uint16_t *name, uint8_t nlen, int64_t vcn, ntfs_actx_t *c);
int actx_commit(ntfs_actx_t *c);
void actx_put(ntfs_actx_t *c);
static inline uint8_t *actx_attr(const ntfs_actx_t *c) { return c->rec + c->off; }

int na_open(ntfs_attr_t *na, ntfs_inode_t *ni, uint32_t type, const uint16_t *name, uint8_t nlen);
void na_close(ntfs_attr_t *na);
int na_refresh(ntfs_attr_t *na);
int na_map(ntfs_attr_t *na, int64_t vcn, int64_t *lcn, int64_t *count);
int64_t na_pread(ntfs_attr_t *na, uint64_t pos, size_t len, void *buf);
int64_t na_pwrite(ntfs_attr_t *na, uint64_t pos, size_t len, const void *buf);
int na_write_raw(ntfs_attr_t *na, uint64_t pos, size_t len, const void *buf);
int na_truncate(ntfs_attr_t *na, uint64_t size);
int na_extend_zeroed(ntfs_attr_t *na, uint64_t size);
int na_make_nonres(ntfs_attr_t *na);
int na_trim(ntfs_attr_t *na);
int na_free_all_clusters(ntfs_inode_t *ni);

int cl_alloc(ntfs_vol_t *v, int64_t count, int64_t hint, ntfs_rl_t *out, int64_t vcn);
int cl_free(ntfs_vol_t *v, int64_t lcn, int64_t count);
int cl_count_free(ntfs_vol_t *v);

int mft_alloc(ntfs_vol_t *v, uint64_t *no, uint16_t *seq);
int mft_free(ntfs_vol_t *v, uint64_t no);

uint8_t *page_get(ntfs_vol_t *v, ntfs_attr_t *na, int64_t page, bool fixup, bool noread, int *err);
void page_put(ntfs_vol_t *v, uint8_t *data);
int page_write(ntfs_vol_t *v, ntfs_attr_t *na, uint8_t *data, uint32_t off, uint32_t len, bool fixup);
void page_invalidate(ntfs_vol_t *v, uint64_t mft_no);

int bmp_test(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t bit);
int bmp_set(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t bit, uint64_t count, bool val);
int64_t bmp_find_zero(ntfs_vol_t *v, ntfs_attr_t *na, uint64_t start, uint64_t limit);

uint16_t up_char(ntfs_vol_t *v, uint16_t c);
int name_collate(ntfs_vol_t *v, const uint16_t *a, uint32_t alen, const uint16_t *b, uint32_t blen, bool exact);

int utf8_to_utf16(const char *s, size_t slen, uint16_t *out, uint32_t max);
int utf16_to_utf8(const uint16_t *u, uint32_t n, char *out, size_t max);

/* ---- index (ntfs_index.c) -------------------------------------------- */
typedef struct {
    ntfs_vol_t *vol;
    ntfs_inode_t *dir;
    ntfs_attr_t ia, bm;
    bool has_ia;
} ntfs_index_t;

#define NTFS_FN_MAX (FN_NAME + 2 * NTFS_MAX_NAME)

int idx_open(ntfs_index_t *ix, ntfs_inode_t *dir);
void idx_close(ntfs_index_t *ix);
/* Case-insensitive lookup. fn (NTFS_FN_MAX bytes) receives the key. */
int idx_lookup(ntfs_index_t *ix, const uint16_t *name, uint32_t nlen, uint64_t *mref, uint8_t *fn);
/* Next entry after key `after` (NULL = first). */
int idx_next(ntfs_index_t *ix, const uint8_t *after, uint64_t *mref, uint8_t *fn);
int idx_insert(ntfs_index_t *ix, const uint8_t *fn, uint32_t fnlen, uint64_t mref);
int idx_delete(ntfs_index_t *ix, const uint8_t *fn);
int idx_update(ntfs_index_t *ix, const uint8_t *fn, uint32_t fnlen);
int idx_is_empty(ntfs_index_t *ix);
/* Move the root entries into an index block to free record space. */
int idx_compact_root(ntfs_index_t *ix);

static inline uint32_t fn_len(const uint8_t *fn) { return FN_NAME + 2u * fn[FN_NLEN]; }

#endif
