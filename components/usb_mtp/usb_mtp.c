/*
 * USB MTP mode: the SD card is offered to the host as an MTP device.
 *
 * In contrast to MSC the host never sees sectors, only files and folders.
 * The card stays mounted on the ESP (sd_card VFS at SD_CARD_MOUNT_POINT, any
 * supported file system), every
 * host request is mapped to open/read/write/unlink/mkdir here. FormatStore is
 * not offered, so the host cannot format the card.
 *
 * All TinyUSB callbacks run in the TinyUSB task, so the state below is only
 * touched from that task (and from init/deinit while the task is stopped).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>

#include "usb_mtp.h"
#include "sd_card.h"
#include "tinyusb.h"
#include "tusb.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_log.h"

#if !CFG_TUD_MTP
#error "tusb_mtp_config.h was not force-included (see CMakeLists.txt)"
#endif

static const char *TAG = "USB_MTP";

/* ------------------------------------------------------------------------ */
/* Settings                                                                  */
/* ------------------------------------------------------------------------ */

#define STORAGE_ID       0x00010001u  /* physical 1, logical 1 */
#define PARENT_ROOT      0xFFFFFFFFu  /* "root folder" in command parameters */
#define MAX_PATH_LEN     512
#define MAX_DEPTH        32
#define MAX_OBJECTS      4096         /* no PSRAM: keep the handle table small */
#define IO_BUF_SIZE      (32 * 1024)  /* file read/write staging */
#define IO_BUF_MIN       (4 * 1024)
#define HDR_LEN          ((uint32_t)sizeof(mtp_container_header_t))
/* 0x200E; TinyUSB spells it MPT_RESC_STORE_READ_ONLY */
#define MTP_RESP_STORE_READ_ONLY 0x200Eu

#define DEV_MANUFACTURER "Josho"
#define DEV_MODEL        "Josho"
#define DEV_VERSION      "1.0"
#define DEV_FRIENDLY     "Josho"
#define STORAGE_DESC     "SD Card"

/* ------------------------------------------------------------------------ */
/* USB descriptors                                                           */
/* ------------------------------------------------------------------------ */

enum { ITF_MTP = 0, ITF_COUNT };
enum { STR_LANG = 0, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_MTP, STR_COUNT };

#define EP_MTP_EVT 0x81
#define EP_MTP_OUT 0x02
#define EP_MTP_IN  0x82
#define MTP_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_MTP_DESC_LEN)

static const uint8_t s_fs_cfg[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, MTP_CFG_LEN, 0, 100),
    TUD_MTP_DESCRIPTOR(ITF_MTP, STR_MTP, EP_MTP_EVT, 64, 10, EP_MTP_OUT, EP_MTP_IN, 64),
};
_Static_assert(sizeof(s_fs_cfg) == MTP_CFG_LEN, "MTP configuration descriptor length drifted");

/* Own PID, so the host does not reuse the driver it bound to the MSC mode. */
static const tusb_desc_device_t s_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,   /* class is defined by the interface */
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,
    .idProduct          = 0x8003,
    .bcdDevice          = 0x0100,
    .iManufacturer      = STR_MANUF,
    .iProduct           = STR_PRODUCT,
    .iSerialNumber      = STR_SERIAL,
    .bNumConfigurations = 1,
};

static const char s_lang[] = {0x09, 0x04};
static char s_serial[13];
static const char *s_strings[STR_COUNT] = {
    [STR_LANG]    = s_lang,
    [STR_MANUF]   = DEV_MANUFACTURER,
    [STR_PRODUCT] = "Josho",
    [STR_SERIAL]  = s_serial,
    [STR_MTP]     = "MTP",          /* libmtp looks for this interface name */
};

/* ------------------------------------------------------------------------ */
/* State                                                                     */
/* ------------------------------------------------------------------------ */

static bool s_running;
static bool s_we_mounted;     /* we mounted the card and must unmount it */
static bool s_session_open;

/* Object table. Handle = index + 1, handles are never reused in a session.
 * parent 0 = root of the card. name == NULL marks a removed entry. */
typedef struct {
    char    *name;
    uint32_t parent;
    uint8_t  is_dir;
    uint8_t  seen;
} mtp_obj_t;

static mtp_obj_t *s_objs;
static uint32_t   s_nobj;
static uint32_t   s_objcap;

/* Dataset buffer: datasets we send and the ObjectInfo we receive. */
static uint8_t  *s_buf;
static uint32_t  s_buf_len;
static uint32_t  s_buf_cap;
static bool      s_buf_oom;

/* File staging buffer. */
static uint8_t  *s_io;
static uint32_t  s_io_cap;
static uint32_t  s_io_len;
static uint32_t  s_io_pos;

/* Current data phase. */
typedef enum {
    X_NONE = 0,
    X_IN_BUF,    /* sending s_buf */
    X_IN_FILE,   /* sending file contents from s_fd */
    X_OUT_BUF,   /* receiving a dataset into s_buf */
    X_OUT_FILE,  /* receiving file contents into s_fd */
} xfer_t;

static xfer_t   s_x;
static int      s_fd = -1;
static uint32_t s_x_total;    /* payload bytes of this data phase */
static uint32_t s_x_done;     /* payload bytes handled so far */
static uint16_t s_x_err;      /* != 0: response code to report at the end */

/* Between SendObjectInfo and SendObject. */
static uint32_t s_soi_parent;     /* parent given in the SendObjectInfo command */
static uint32_t s_pend_handle;
static uint32_t s_pend_size;

static char s_path[MAX_PATH_LEN];
static char s_name[255 * 3 + 1];

/* ------------------------------------------------------------------------ */
/* Object table                                                              */
/* ------------------------------------------------------------------------ */

static mtp_obj_t *obj_get(uint32_t h)
{
    if (h == 0 || h > s_nobj || s_objs[h - 1].name == NULL)
        return NULL;
    return &s_objs[h - 1];
}

static uint32_t obj_find(uint32_t parent, const char *name)
{
    for (uint32_t i = 0; i < s_nobj; i++) {
        if (s_objs[i].parent == parent && s_objs[i].name && strcmp(s_objs[i].name, name) == 0)
            return i + 1;
    }
    return 0;
}

static uint32_t obj_add(uint32_t parent, const char *name, bool is_dir)
{
    if (s_nobj == s_objcap) {
        if (s_objcap >= MAX_OBJECTS) {
            ESP_LOGW(TAG, "Object table full (%d)", MAX_OBJECTS);
            return 0;
        }
        uint32_t cap = s_objcap ? s_objcap * 2 : 256;
        if (cap > MAX_OBJECTS)
            cap = MAX_OBJECTS;
        mtp_obj_t *n = realloc(s_objs, cap * sizeof(*n));
        if (!n)
            return 0;
        s_objs = n;
        s_objcap = cap;
    }
    char *copy = strdup(name);
    if (!copy)
        return 0;
    s_objs[s_nobj] = (mtp_obj_t){ .name = copy, .parent = parent, .is_dir = is_dir, .seen = 1 };
    return ++s_nobj;
}

static uint32_t obj_find_or_add(uint32_t parent, const char *name, bool is_dir)
{
    uint32_t h = obj_find(parent, name);
    if (h) {
        s_objs[h - 1].is_dir = is_dir;
        return h;
    }
    return obj_add(parent, name, is_dir);
}

static void obj_remove(uint32_t h);

static void obj_remove_children(uint32_t h)
{
    for (uint32_t i = 0; i < s_nobj; i++) {
        if (s_objs[i].name && s_objs[i].parent == h)
            obj_remove(i + 1);
    }
}

static void obj_remove(uint32_t h)
{
    mtp_obj_t *o = obj_get(h);
    if (!o)
        return;
    if (o->is_dir)
        obj_remove_children(h);
    free(s_objs[h - 1].name);
    s_objs[h - 1].name = NULL;
}

static void obj_clear(void)
{
    for (uint32_t i = 0; i < s_nobj; i++)
        free(s_objs[i].name);
    free(s_objs);
    s_objs = NULL;
    s_nobj = 0;
    s_objcap = 0;
}

/* Full VFS path of an object, h == 0 is the card root. */
static bool obj_path(uint32_t h, char *out, size_t cap)
{
    uint32_t chain[MAX_DEPTH];
    int depth = 0;
    while (h) {
        mtp_obj_t *o = obj_get(h);
        if (!o || depth == MAX_DEPTH)
            return false;
        chain[depth++] = h;
        h = o->parent;
    }
    size_t len = (size_t)snprintf(out, cap, "%s", SD_CARD_MOUNT_POINT);
    for (int i = depth - 1; i >= 0; i--) {
        if (len >= cap)
            return false;
        len += (size_t)snprintf(out + len, cap - len, "/%s", s_objs[chain[i] - 1].name);
    }
    return len < cap;
}

/* Read one directory into the table and append its handles to *list.
 * Entries that vanished from the card are dropped from the table. */
static uint16_t list_dir(uint32_t parent, uint32_t **list, uint32_t *n, uint32_t *cap)
{
    if (!obj_path(parent, s_path, sizeof(s_path)))
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    DIR *d = opendir(s_path);
    if (!d) {
        ESP_LOGW(TAG, "opendir %s: %s", s_path, strerror(errno));
        return MTP_RESP_ACCESS_DENIED;
    }

    for (uint32_t i = 0; i < s_nobj; i++) {
        if (s_objs[i].parent == parent)
            s_objs[i].seen = 0;
    }

    uint16_t rc = MTP_RESP_OK;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        uint32_t h = obj_find_or_add(parent, e->d_name, e->d_type == DT_DIR);
        if (!h) {
            rc = MTP_RESP_GENERAL_ERROR;
            break;
        }
        s_objs[h - 1].seen = 1;
        if (*n == *cap) {
            uint32_t nc = *cap ? *cap * 2 : 64;
            uint32_t *nl = realloc(*list, nc * sizeof(uint32_t));
            if (!nl) {
                rc = MTP_RESP_GENERAL_ERROR;
                break;
            }
            *list = nl;
            *cap = nc;
        }
        (*list)[(*n)++] = h;
    }
    closedir(d);

    if (rc == MTP_RESP_OK) {
        for (uint32_t i = 0; i < s_nobj; i++) {
            if (s_objs[i].name && s_objs[i].parent == parent && !s_objs[i].seen)
                obj_remove(i + 1);
        }
    }
    return rc;
}

/* ------------------------------------------------------------------------ */
/* File name encoding                                                        */
/* ------------------------------------------------------------------------ */

/* Next code point of a VFS file name. sd_card exposes every file system
 * with UTF-8 names (FatFs is configured with CONFIG_FATFS_API_ENCODING_UTF_8). */
static uint32_t name_next_cp(const char **ps)
{
    const uint8_t *s = (const uint8_t *)*ps;
    uint32_t c = s[0];
    int extra;
    if (c < 0x80) {
        extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
        c &= 0x1F;
        extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
        c &= 0x0F;
        extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
        c &= 0x07;
        extra = 3;
    } else {
        *ps += 1;
        return '?';
    }
    for (int i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *ps += i;
            return '?';
        }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *ps += 1 + extra;
    return c;
}

/* Append one code point (UTF-8) to a VFS file name. */
static size_t name_put_cp(char *out, size_t pos, size_t cap, uint32_t c)
{
    char b[4];
    size_t n;
    if (c < 0x80) {
        b[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        b[0] = (char)(0xC0 | (c >> 6));
        b[1] = (char)(0x80 | (c & 0x3F));
        n = 2;
    } else if (c < 0x10000) {
        b[0] = (char)(0xE0 | (c >> 12));
        b[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[2] = (char)(0x80 | (c & 0x3F));
        n = 3;
    } else {
        b[0] = (char)(0xF0 | (c >> 18));
        b[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[3] = (char)(0x80 | (c & 0x3F));
        n = 4;
    }
    if (pos + n >= cap)
        return pos;
    memcpy(out + pos, b, n);
    return pos + n;
}

/* ------------------------------------------------------------------------ */
/* Dataset buffer                                                            */
/* ------------------------------------------------------------------------ */

static void buf_reset(void)
{
    s_buf_len = 0;
    s_buf_oom = false;
}

static bool buf_reserve(uint32_t add)
{
    if (s_buf_oom)
        return false;
    if (s_buf_len + add <= s_buf_cap)
        return true;
    uint32_t cap = s_buf_cap ? s_buf_cap : 1024;
    while (cap < s_buf_len + add)
        cap *= 2;
    uint8_t *n = realloc(s_buf, cap);
    if (!n) {
        s_buf_oom = true;
        return false;
    }
    s_buf = n;
    s_buf_cap = cap;
    return true;
}

static void buf_raw(const void *p, uint32_t len)
{
    if (buf_reserve(len)) {
        memcpy(s_buf + s_buf_len, p, len);
        s_buf_len += len;
    }
}

static void buf_u8(uint8_t v)   { buf_raw(&v, 1); }
static void buf_u16(uint16_t v) { buf_raw(&v, 2); }
static void buf_u32(uint32_t v) { buf_raw(&v, 4); }
static void buf_u64(uint64_t v) { buf_raw(&v, 8); }

/* MTP string from a VFS name (UTF-8). */
static void buf_name(const char *s)
{
    uint16_t u[255];
    uint32_t n = 0;
    while (*s && n < 254 - 1) {
        uint32_t c = name_next_cp(&s);
        if (c >= 0x10000) {
            if (n + 2 > 254 - 1)
                break;
            c -= 0x10000;
            u[n++] = (uint16_t)(0xD800 | (c >> 10));
            u[n++] = (uint16_t)(0xDC00 | (c & 0x3FF));
        } else {
            u[n++] = (uint16_t)c;
        }
    }
    if (n == 0) {
        buf_u8(0);
        return;
    }
    u[n++] = 0;
    buf_u8((uint8_t)n);
    buf_raw(u, n * 2);
}

/* MTP string from plain ASCII. */
static void buf_str(const char *s)
{
    buf_name(s); /* ASCII is valid UTF-8 */
}

static void buf_date(time_t t)
{
    char d[20];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(d, sizeof(d), "%Y%m%dT%H%M%S", &tm);
    buf_str(d);
}

/* ------------------------------------------------------------------------ */
/* Data phase helpers                                                        */
/* ------------------------------------------------------------------------ */

static bool io_alloc(void)
{
    if (s_io)
        return true;
    for (uint32_t sz = IO_BUF_SIZE; sz >= IO_BUF_MIN; sz /= 2) {
        s_io = heap_caps_malloc(sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (s_io) {
            s_io_cap = sz;
            return true;
        }
    }
    return false;
}

/* Drop whatever transfer is in progress. A half-written upload is deleted. */
static void xfer_abort(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
        if (s_x == X_OUT_FILE && s_pend_handle) {
            if (obj_path(s_pend_handle, s_path, sizeof(s_path)))
                unlink(s_path);
            obj_remove(s_pend_handle);
        }
    }
    if (s_x == X_OUT_FILE)
        s_pend_handle = 0;
    s_x = X_NONE;
    s_x_total = s_x_done = 0;
    s_x_err = 0;
    s_io_len = s_io_pos = 0;
}

static void session_reset(void)
{
    xfer_abort();
    s_pend_handle = 0;
    s_pend_size = 0;
    obj_clear();
    s_session_open = false;
}

/* Fill dst with the next n payload bytes of the IN phase. */
static void in_fill(uint8_t *dst, uint32_t n)
{
    if (s_x == X_IN_BUF) {
        memcpy(dst, s_buf + s_x_done, n);
    } else if (s_x == X_IN_FILE) {
        uint32_t got = 0;
        while (got < n) {
            if (s_io_pos >= s_io_len) {
                ssize_t r = s_x_err ? -1 : read(s_fd, s_io, s_io_cap);
                if (r <= 0) {
                    /* File shrank or read error: pad, report at the end. */
                    if (!s_x_err)
                        s_x_err = MTP_RESP_INCOMPLETE_TRANSFER;
                    memset(dst + got, 0, n - got);
                    break;
                }
                s_io_len = (uint32_t)r;
                s_io_pos = 0;
            }
            uint32_t c = n - got;
            if (c > s_io_len - s_io_pos)
                c = s_io_len - s_io_pos;
            memcpy(dst + got, s_io + s_io_pos, c);
            s_io_pos += c;
            got += c;
        }
    }
    s_x_done += n;
}

/* Start the IN data phase with `total` payload bytes from s_buf or s_fd. */
static int32_t in_start(tud_mtp_cb_data_t *cb, xfer_t kind, uint32_t total)
{
    mtp_container_info_t *io = &cb->io_container;
    s_x = kind;
    s_x_total = total;
    s_x_done = 0;
    s_x_err = 0;
    io->header->len = HDR_LEN + total;
    uint32_t n = total < io->payload_bytes ? total : io->payload_bytes;
    in_fill(io->payload, n);
    if (!tud_mtp_data_send(io)) {
        ESP_LOGE(TAG, "data_send failed");
        return -1;
    }
    return 0;
}

static int32_t in_start_buf(tud_mtp_cb_data_t *cb)
{
    if (s_buf_oom)
        return MTP_RESP_GENERAL_ERROR;
    return in_start(cb, X_IN_BUF, s_buf_len);
}

/* Write upload data through the staging buffer. */
static void out_flush(void)
{
    if (s_io_len == 0)
        return;
    if (!s_x_err) {
        ssize_t w = write(s_fd, s_io, s_io_len);
        if (w != (ssize_t)s_io_len) {
            ESP_LOGE(TAG, "write failed: %s", strerror(errno));
            s_x_err = (errno == ENOSPC) ? MTP_RESP_STORE_FULL : MTP_RESP_GENERAL_ERROR;
        }
    }
    s_io_len = 0;
}

static void out_write(const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t c = s_io_cap - s_io_len;
        if (c > n)
            c = n;
        memcpy(s_io + s_io_len, p, c);
        s_io_len += c;
        p += c;
        n -= c;
        if (s_io_len == s_io_cap)
            out_flush();
    }
}

/* ------------------------------------------------------------------------ */
/* Operations                                                                */
/* ------------------------------------------------------------------------ */

static uint16_t object_format(const char *name, bool is_dir)
{
    if (is_dir)
        return MTP_OBJ_FORMAT_ASSOCIATION;
    const char *dot = strrchr(name, '.');
    if (!dot)
        return MTP_OBJ_FORMAT_UNDEFINED;
    static const struct { const char *ext; uint16_t fmt; } map[] = {
        { "txt", MTP_OBJ_FORMAT_TEXT },      { "htm", MTP_OBJ_FORMAT_HTML },
        { "html", MTP_OBJ_FORMAT_HTML },     { "wav", MTP_OBJ_FORMAT_WAV },
        { "mp3", MTP_OBJ_FORMAT_MP3 },       { "avi", MTP_OBJ_FORMAT_AVI },
        { "mpg", MTP_OBJ_FORMAT_MPEG },      { "mpeg", MTP_OBJ_FORMAT_MPEG },
        { "jpg", MTP_OBJ_FORMAT_EXIF_JPEG }, { "jpeg", MTP_OBJ_FORMAT_EXIF_JPEG },
        { "bmp", MTP_OBJ_FORMAT_BMP },       { "gif", MTP_OBJ_FORMAT_GIF },
        { "png", MTP_OBJ_FORMAT_PNG },       { "tif", MTP_OBJ_FORMAT_TIFF },
        { "tiff", MTP_OBJ_FORMAT_TIFF },     { "mp4", MTP_OBJ_FORMAT_MP4 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcasecmp(dot + 1, map[i].ext) == 0)
            return map[i].fmt;
    }
    return MTP_OBJ_FORMAT_UNDEFINED;
}

static int32_t op_get_device_info(tud_mtp_cb_data_t *cb)
{
    /* The class driver already put the fixed part into the container. */
    mtp_container_info_t *io = &cb->io_container;
    (void)mtp_container_add_cstring(io, DEV_MANUFACTURER);
    (void)mtp_container_add_cstring(io, DEV_MODEL);
    (void)mtp_container_add_cstring(io, DEV_VERSION);
    (void)mtp_container_add_cstring(io, s_serial);
    s_x = X_NONE;
    return tud_mtp_data_send(io) ? 0 : MTP_RESP_DEVICE_BUSY;
}

static int32_t op_open_session(tud_mtp_cb_data_t *cb)
{
    if (cb->command_container->params[0] == 0)
        return MTP_RESP_INVALID_PARAMETER;
    /* A host that crashed never closed its session; just start a new one. */
    session_reset();
    s_session_open = true;
    return MTP_RESP_OK;
}

static int32_t op_close_session(tud_mtp_cb_data_t *cb)
{
    (void)cb;
    if (!s_session_open)
        return MTP_RESP_SESSION_NOT_OPEN;
    session_reset();
    return MTP_RESP_OK;
}

static int32_t op_get_storage_ids(tud_mtp_cb_data_t *cb)
{
    buf_reset();
    buf_u32(1);
    buf_u32(STORAGE_ID);
    return in_start_buf(cb);
}

static int32_t op_get_storage_info(tud_mtp_cb_data_t *cb)
{
    if (cb->command_container->params[0] != STORAGE_ID)
        return MTP_RESP_INVALID_STORAGE_ID;
    uint64_t total = 0, free_b = 0;
    if (sd_card_get_space(&total, &free_b) != ESP_OK)
        return MTP_RESP_STORE_NOT_AVAILABLE;

    /* e.g. an NTFS volume Windows left in hibernation is mounted read-only */
    const bool ro = sd_card_is_read_only();
    buf_reset();
    buf_u16(ro ? MTP_STORAGE_TYPE_REMOVABLE_ROM : MTP_STORAGE_TYPE_REMOVABLE_RAM);
    buf_u16(MTP_FILESYSTEM_TYPE_GENERIC_HIERARCHICAL);
    buf_u16(ro ? MTP_ACCESS_CAPABILITY_READ_ONLY_WITHOUT_OBJECT_DELETION
               : MTP_ACCESS_CAPABILITY_READ_WRITE);
    buf_u64(total);
    buf_u64(free_b);
    buf_u32(0xFFFFFFFFu); /* free space in objects: not used */
    buf_str(STORAGE_DESC);
    buf_str("");          /* volume identifier */
    return in_start_buf(cb);
}

static int32_t op_get_device_prop(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    if ((uint16_t)cmd->params[0] != MTP_DEV_PROP_DEVICE_FRIENDLY_NAME)
        return MTP_RESP_DEVICE_PROP_NOT_SUPPORTED;

    buf_reset();
    if (cmd->header.code == MTP_OP_GET_DEVICE_PROP_DESC) {
        buf_u16(MTP_DEV_PROP_DEVICE_FRIENDLY_NAME);
        buf_u16(MTP_DATA_TYPE_STR);
        buf_u8(MTP_MODE_GET);
        buf_str(DEV_FRIENDLY); /* factory default */
        buf_str(DEV_FRIENDLY); /* current value */
        buf_u8(0);             /* no form */
    } else {
        buf_str(DEV_FRIENDLY);
    }
    return in_start_buf(cb);
}

/* Collect handles for GetObjectHandles / GetNumObjects. */
static uint16_t collect_handles(const mtp_container_command_t *cmd, uint32_t **out, uint32_t *out_n)
{
    const uint32_t storage = cmd->params[0];
    const uint32_t format  = cmd->params[1];
    const uint32_t parent  = cmd->params[2];
    *out = NULL;
    *out_n = 0;

    if (storage != 0xFFFFFFFFu && storage != STORAGE_ID)
        return MTP_RESP_INVALID_STORAGE_ID;

    /* 0 = every object on the card, 0xFFFFFFFF = objects in the root. */
    const bool all = (parent == 0);
    uint32_t start = (parent == 0 || parent == PARENT_ROOT) ? 0 : parent;
    if (start) {
        mtp_obj_t *o = obj_get(start);
        if (!o)
            return MTP_RESP_INVALID_OBJECT_HANDLE;
        if (!o->is_dir)
            return MTP_RESP_INVALID_PARENT_OBJECT;
    }

    uint32_t *list = NULL, n = 0, cap = 0;
    uint16_t rc = list_dir(start, &list, &n, &cap);
    /* Walk the tree breadth first; the list doubles as the queue. */
    for (uint32_t i = 0; all && rc == MTP_RESP_OK && i < n; i++) {
        mtp_obj_t *o = obj_get(list[i]);
        if (o && o->is_dir)
            rc = list_dir(list[i], &list, &n, &cap);
    }
    if (rc != MTP_RESP_OK) {
        free(list);
        return rc;
    }

    if (format != 0) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) {
            mtp_obj_t *o = obj_get(list[i]);
            if (o && object_format(o->name, o->is_dir) == format)
                list[k++] = list[i];
        }
        n = k;
    }
    *out = list;
    *out_n = n;
    return MTP_RESP_OK;
}

static int32_t op_get_object_handles(tud_mtp_cb_data_t *cb)
{
    uint32_t *list, n;
    uint16_t rc = collect_handles(cb->command_container, &list, &n);
    if (rc != MTP_RESP_OK)
        return rc;
    buf_reset();
    buf_u32(n);
    buf_raw(list, n * sizeof(uint32_t));
    free(list);
    return in_start_buf(cb);
}

static int32_t op_get_num_objects(tud_mtp_cb_data_t *cb)
{
    uint32_t *list, n;
    uint16_t rc = collect_handles(cb->command_container, &list, &n);
    if (rc != MTP_RESP_OK)
        return rc;
    free(list);
    (void)mtp_container_add_uint32(&cb->io_container, n);
    return MTP_RESP_OK;
}

static int32_t op_get_object_info(tud_mtp_cb_data_t *cb)
{
    const uint32_t h = cb->command_container->params[0];
    mtp_obj_t *o = obj_get(h);
    if (!o || !obj_path(h, s_path, sizeof(s_path)))
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    struct stat st;
    if (stat(s_path, &st) != 0) {
        obj_remove(h);
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    }
    const bool is_dir = S_ISDIR(st.st_mode);
    o->is_dir = is_dir;

    mtp_object_info_header_t info = {
        .storage_id             = STORAGE_ID,
        .object_format          = object_format(o->name, is_dir),
        .protection_status      = MTP_PROTECTION_STATUS_NO_PROTECTION,
        .object_compressed_size = is_dir ? 0 : (uint32_t)st.st_size,
        .thumb_format           = MTP_OBJ_FORMAT_UNDEFINED,
        .parent_object          = o->parent,
        .association_type       = is_dir ? MTP_ASSOCIATION_GENERIC_FOLDER : MTP_ASSOCIATION_UNDEFINED,
    };
    buf_reset();
    buf_raw(&info, sizeof(info));
    buf_name(o->name);
    buf_date(st.st_mtime); /* created: FAT keeps it, the VFS does not expose it */
    buf_date(st.st_mtime); /* modified */
    buf_str("");           /* keywords */
    return in_start_buf(cb);
}

/* GetObject and GetPartialObject. */
static int32_t op_get_object(tud_mtp_cb_data_t *cb)
{
    const mtp_container_command_t *cmd = cb->command_container;
    const uint32_t h = cmd->params[0];
    mtp_obj_t *o = obj_get(h);
    if (!o || !obj_path(h, s_path, sizeof(s_path)))
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    if (o->is_dir)
        return MTP_RESP_INVALID_OBJECT_HANDLE;

    struct stat st;
    if (stat(s_path, &st) != 0)
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    if (!io_alloc())
        return MTP_RESP_DEVICE_BUSY;

    uint32_t size = (uint32_t)st.st_size;
    uint32_t offset = 0;
    if (cmd->header.code == MTP_OP_GET_PARTIAL_OBJECT) {
        offset = cmd->params[1];
        if (offset > size)
            offset = size;
        if (size - offset > cmd->params[2])
            size = offset + cmd->params[2];
    }

    s_fd = open(s_path, O_RDONLY);
    if (s_fd < 0)
        return MTP_RESP_ACCESS_DENIED;
    if (offset && lseek(s_fd, offset, SEEK_SET) != (off_t)offset) {
        close(s_fd);
        s_fd = -1;
        return MTP_RESP_GENERAL_ERROR;
    }
    s_io_len = s_io_pos = 0;
    return in_start(cb, X_IN_FILE, size - offset);
}

/* Delete a folder with everything in it. `path` is used as scratch space. */
static bool rm_tree(char *path, size_t cap)
{
    DIR *d = opendir(path);
    if (!d)
        return false;
    const size_t base = strlen(path);
    bool ok = true;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (base + 1 + strlen(e->d_name) + 1 > cap) {
            ok = false;
            continue;
        }
        path[base] = '/';
        strcpy(path + base + 1, e->d_name);
        if (e->d_type == DT_DIR) {
            if (!rm_tree(path, cap))
                ok = false;
        } else if (unlink(path) != 0) {
            ok = false;
        }
        path[base] = '\0';
    }
    closedir(d);
    if (ok && rmdir(path) != 0)
        ok = false;
    return ok;
}

static int32_t op_delete_object(tud_mtp_cb_data_t *cb)
{
    if (sd_card_is_read_only())
        return MTP_RESP_STORE_READ_ONLY;
    const uint32_t h = cb->command_container->params[0];
    if (h == 0xFFFFFFFFu) {
        /* "Delete everything" would be a format by other means. */
        ESP_LOGW(TAG, "Refused DeleteObject(all)");
        return MTP_RESP_PARAMETER_NOT_SUPPORTED;
    }
    mtp_obj_t *o = obj_get(h);
    if (!o || !obj_path(h, s_path, sizeof(s_path)))
        return MTP_RESP_INVALID_OBJECT_HANDLE;

    bool ok;
    if (o->is_dir) {
        ok = rm_tree(s_path, sizeof(s_path));
    } else {
        ok = (unlink(s_path) == 0 || errno == ENOENT);
    }
    if (!ok) {
        /* Some of it may be gone; let the next listing resync the table. */
        if (o->is_dir)
            obj_remove_children(h);
        ESP_LOGW(TAG, "Delete failed for %s", s_path);
        return o->is_dir ? MTP_RESP_PARTIAL_DELETION : MTP_RESP_ACCESS_DENIED;
    }
    obj_remove(h);
    return MTP_RESP_OK;
}

static int32_t op_send_object_info(tud_mtp_cb_data_t *cb)
{
    if (sd_card_is_read_only())
        return MTP_RESP_STORE_READ_ONLY;
    const mtp_container_command_t *cmd = cb->command_container;
    const uint32_t storage = cmd->params[0];
    const uint32_t parent  = cmd->params[1];

    if (storage != 0 && storage != 0xFFFFFFFFu && storage != STORAGE_ID)
        return MTP_RESP_INVALID_STORAGE_ID;
    s_soi_parent = (parent == 0 || parent == PARENT_ROOT) ? 0 : parent;
    if (s_soi_parent) {
        mtp_obj_t *o = obj_get(s_soi_parent);
        if (!o || !o->is_dir)
            return MTP_RESP_INVALID_PARENT_OBJECT;
    }

    /* A new ObjectInfo replaces one whose SendObject never came. */
    s_pend_handle = 0;
    buf_reset();
    s_x = X_OUT_BUF;
    s_x_total = 0; /* unknown until the data container arrives */
    s_x_done = 0;
    s_x_err = 0;
    return tud_mtp_data_receive(&cb->io_container) ? 0 : -1;
}

/* Convert the MTP file name at p (UTF-16) to a safe VFS name in s_name. */
static bool parse_name(const uint8_t *p, const uint8_t *end)
{
    if (p >= end)
        return false;
    uint32_t nchars = *p++;
    if (nchars == 0 || p + nchars * 2 > end)
        return false;

    size_t pos = 0;
    for (uint32_t i = 0; i < nchars; i++) {
        uint32_t c = (uint32_t)p[2 * i] | ((uint32_t)p[2 * i + 1] << 8);
        if (c == 0)
            break;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < nchars) {
            uint32_t lo = (uint32_t)p[2 * i + 2] | ((uint32_t)p[2 * i + 3] << 8);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (c < 0x20 || (c < 0x80 && strchr("/\\:*?\"<>|", (int)c) != NULL))
            c = '_';
        pos = name_put_cp(s_name, pos, sizeof(s_name), c);
    }
    /* FAT drops trailing dots and spaces; do it here so the names match. */
    while (pos > 0 && (s_name[pos - 1] == '.' || s_name[pos - 1] == ' '))
        pos--;
    s_name[pos] = '\0';
    return pos > 0;
}

/* Data phase of SendObjectInfo is complete: create the folder or remember
 * the file for SendObject. Fills the response. */
static void finish_send_object_info(mtp_container_info_t *resp)
{
    mtp_object_info_header_t info;
    if (s_buf_oom || s_buf_len < sizeof(info) + 1) {
        resp->header->code = MTP_RESP_INVALID_DATASET;
        return;
    }
    memcpy(&info, s_buf, sizeof(info));
    if (!parse_name(s_buf + sizeof(info), s_buf + s_buf_len)) {
        resp->header->code = MTP_RESP_INVALID_DATASET;
        return;
    }
    if (!obj_path(s_soi_parent, s_path, sizeof(s_path)) ||
        strlen(s_path) + 1 + strlen(s_name) + 1 > sizeof(s_path)) {
        resp->header->code = MTP_RESP_INVALID_PARENT_OBJECT;
        return;
    }
    strcat(s_path, "/");
    strcat(s_path, s_name);

    const bool is_dir = (info.object_format == MTP_OBJ_FORMAT_ASSOCIATION);
    struct stat st;
    const bool exists = (stat(s_path, &st) == 0);
    if (exists && S_ISDIR(st.st_mode) != is_dir) {
        resp->header->code = MTP_RESP_ACCESS_DENIED;
        return;
    }

    if (is_dir) {
        if (!exists && mkdir(s_path, 0775) != 0) {
            ESP_LOGW(TAG, "mkdir %s: %s", s_path, strerror(errno));
            resp->header->code = MTP_RESP_ACCESS_DENIED;
            return;
        }
    } else {
        if (info.object_compressed_size == 0xFFFFFFFFu) {
            resp->header->code = MTP_RESP_OBJECT_TOO_LARGE; /* >= 4 GiB, FAT32 cannot store it */
            return;
        }
        uint64_t total = 0, free_b = 0;
        if (sd_card_get_space(&total, &free_b) == ESP_OK &&
            info.object_compressed_size > free_b) {
            resp->header->code = MTP_RESP_STORE_FULL;
            return;
        }
    }

    uint32_t h = obj_find_or_add(s_soi_parent, s_name, is_dir);
    if (!h) {
        resp->header->code = MTP_RESP_STORE_FULL;
        return;
    }
    if (!is_dir) {
        s_pend_handle = h;
        s_pend_size = info.object_compressed_size;
    }
    ESP_LOGI(TAG, "New %s: %s (%lu bytes)", is_dir ? "folder" : "file", s_path,
             (unsigned long)info.object_compressed_size);

    (void)mtp_container_add_uint32(resp, STORAGE_ID);
    (void)mtp_container_add_uint32(resp, s_soi_parent);
    (void)mtp_container_add_uint32(resp, h);
    resp->header->code = MTP_RESP_OK;
}

static int32_t op_send_object(tud_mtp_cb_data_t *cb)
{
    if (!s_pend_handle || !obj_get(s_pend_handle))
        return MTP_RESP_NO_VALID_OBJECTINFO;
    if (!obj_path(s_pend_handle, s_path, sizeof(s_path)))
        return MTP_RESP_INVALID_OBJECT_HANDLE;
    if (!io_alloc())
        return MTP_RESP_DEVICE_BUSY;

    s_fd = open(s_path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (s_fd < 0) {
        ESP_LOGW(TAG, "open %s: %s", s_path, strerror(errno));
        return MTP_RESP_ACCESS_DENIED;
    }
    s_x = X_OUT_FILE;
    s_x_total = s_pend_size;
    s_x_done = 0;
    s_x_err = 0;
    s_io_len = s_io_pos = 0;

    mtp_container_info_t *io = &cb->io_container;
    io->header->len = HDR_LEN + s_pend_size;
    return tud_mtp_data_receive(io) ? 0 : -1;
}

static void finish_send_object(mtp_container_info_t *resp, bool xfer_ok)
{
    out_flush();
    if (close(s_fd) != 0 && !s_x_err)
        s_x_err = MTP_RESP_GENERAL_ERROR;
    s_fd = -1;

    if (!xfer_ok && !s_x_err)
        s_x_err = MTP_RESP_INCOMPLETE_TRANSFER;
    if (!s_x_err && s_x_done != s_pend_size)
        s_x_err = MTP_RESP_INCOMPLETE_TRANSFER;

    if (s_x_err) {
        ESP_LOGW(TAG, "Upload of %s failed (0x%04x, %lu/%lu bytes)", s_path, s_x_err,
                 (unsigned long)s_x_done, (unsigned long)s_pend_size);
        if (obj_path(s_pend_handle, s_path, sizeof(s_path)))
            unlink(s_path);
        obj_remove(s_pend_handle);
        resp->header->code = s_x_err;
    } else {
        resp->header->code = MTP_RESP_OK;
    }
    s_pend_handle = 0;
}

/* ------------------------------------------------------------------------ */
/* TinyUSB MTP callbacks                                                     */
/* ------------------------------------------------------------------------ */

typedef int32_t (*op_fn_t)(tud_mtp_cb_data_t *cb);

static const struct {
    uint16_t code;
    bool     needs_session;
    op_fn_t  fn;
} s_ops[] = {
    { MTP_OP_GET_DEVICE_INFO,       false, op_get_device_info    },
    { MTP_OP_OPEN_SESSION,          false, op_open_session       },
    { MTP_OP_CLOSE_SESSION,         false, op_close_session      },
    { MTP_OP_GET_STORAGE_IDS,       true,  op_get_storage_ids    },
    { MTP_OP_GET_STORAGE_INFO,      true,  op_get_storage_info   },
    { MTP_OP_GET_NUM_OBJECTS,       true,  op_get_num_objects    },
    { MTP_OP_GET_OBJECT_HANDLES,    true,  op_get_object_handles },
    { MTP_OP_GET_OBJECT_INFO,       true,  op_get_object_info    },
    { MTP_OP_GET_OBJECT,            true,  op_get_object         },
    { MTP_OP_GET_PARTIAL_OBJECT,    true,  op_get_object         },
    { MTP_OP_DELETE_OBJECT,         true,  op_delete_object      },
    { MTP_OP_SEND_OBJECT_INFO,      true,  op_send_object_info   },
    { MTP_OP_SEND_OBJECT,           true,  op_send_object        },
    { MTP_OP_GET_DEVICE_PROP_DESC,  true,  op_get_device_prop    },
    { MTP_OP_GET_DEVICE_PROP_VALUE, true,  op_get_device_prop    },
};

int32_t tud_mtp_command_received_cb(tud_mtp_cb_data_t *cb)
{
    const uint16_t code = cb->command_container->header.code;
    mtp_container_info_t *io = &cb->io_container;

    /* Leftovers of a cancelled transaction. */
    if (s_x != X_NONE)
        xfer_abort();

    int32_t rc = MTP_RESP_OPERATION_NOT_SUPPORTED;
    for (size_t i = 0; i < sizeof(s_ops) / sizeof(s_ops[0]); i++) {
        if (s_ops[i].code != code)
            continue;
        if (s_ops[i].needs_session && !s_session_open)
            rc = MTP_RESP_SESSION_NOT_OPEN;
        else
            rc = s_ops[i].fn(cb);
        break;
    }
    if (code == MTP_OP_FORMAT_STORE)
        ESP_LOGW(TAG, "Host asked to format the card - refused");
    else if (rc == MTP_RESP_OPERATION_NOT_SUPPORTED)
        ESP_LOGD(TAG, "Unsupported operation 0x%04x", code);

    if (rc > MTP_RESP_UNDEFINED) {
        /* No data phase: answer right away. */
        s_x = X_NONE;
        io->header->code = (uint16_t)rc;
        tud_mtp_response_send(io);
        return 0;
    }
    return rc; /* 0: data phase started, < 0: stall */
}

int32_t tud_mtp_data_xfer_cb(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *io = &cb->io_container;

    switch (s_x) {
    case X_IN_BUF:
    case X_IN_FILE: {
        uint32_t n = s_x_total - s_x_done;
        if (n > io->payload_bytes)
            n = io->payload_bytes;
        in_fill(io->payload, n);
        tud_mtp_data_send(io);
        break;
    }

    case X_OUT_BUF:
    case X_OUT_FILE: {
        uint32_t n = io->payload_bytes;
        if (n > CFG_TUD_MTP_EP_BUFSIZE)
            n = 0; /* header split from data: nothing to take */

        /* TinyUSB quirk: when the last OUT transfer fills the whole buffer
         * it first waits for the ZLP and then reports 0 bytes. The data is
         * still in the endpoint buffer, so take it from there. */
        if (n == 0 && s_x == X_OUT_FILE && cb->total_xferred_bytes >= io->header->len &&
            s_x_done < s_x_total) {
            n = s_x_total - s_x_done;
            uint32_t skip = (s_x_done == 0) ? HDR_LEN : 0;
            if (n + skip <= CFG_TUD_MTP_EP_BUFSIZE)
                io->payload += skip;
            else
                n = 0;
        }

        if (s_x == X_OUT_BUF) {
            buf_raw(io->payload, n);
        } else if (s_x_done + n <= s_x_total) {
            out_write(io->payload, n);
        } else if (!s_x_err) {
            s_x_err = MTP_RESP_INCOMPLETE_TRANSFER; /* host sent more than announced */
        }
        s_x_done += n;

        if (cb->total_xferred_bytes < io->header->len)
            tud_mtp_data_receive(io);
        break;
    }

    default:
        break;
    }
    return 0;
}

int32_t tud_mtp_data_complete_cb(tud_mtp_cb_data_t *cb)
{
    mtp_container_info_t *resp = &cb->io_container;
    const bool ok = (cb->xfer_result == XFER_RESULT_SUCCESS);

    switch (cb->command_container->header.code) {
    case MTP_OP_SEND_OBJECT_INFO:
        if (ok)
            finish_send_object_info(resp);
        else
            resp->header->code = MTP_RESP_INCOMPLETE_TRANSFER;
        break;

    case MTP_OP_SEND_OBJECT:
        finish_send_object(resp, ok);
        break;

    case MTP_OP_GET_PARTIAL_OBJECT:
        (void)mtp_container_add_uint32(resp, s_x_done);
        /* fall through */
    default:
        if (s_x_err)
            resp->header->code = s_x_err;
        else
            resp->header->code = ok ? MTP_RESP_OK : MTP_RESP_INCOMPLETE_TRANSFER;
        break;
    }

    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_x = X_NONE;
    s_x_err = 0;
    tud_mtp_response_send(resp);
    return 0;
}

int32_t tud_mtp_response_complete_cb(tud_mtp_cb_data_t *cb)
{
    (void)cb;
    return 0;
}

bool tud_mtp_request_cancel_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    ESP_LOGI(TAG, "Host cancelled the transfer");
    xfer_abort();
    return true;
}

bool tud_mtp_request_device_reset_cb(tud_mtp_request_cb_data_t *cb)
{
    (void)cb;
    session_reset();
    return true;
}

int32_t tud_mtp_request_get_device_status_cb(tud_mtp_request_cb_data_t *cb)
{
    uint16_t status[2] = { 4, MTP_RESP_OK };
    memcpy(cb->buf, status, sizeof(status));
    return sizeof(status);
}

/* ------------------------------------------------------------------------ */
/* Public API                                                                */
/* ------------------------------------------------------------------------ */

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (event->id == TINYUSB_EVENT_DETACHED)
        session_reset();
}

bool usb_mtp_is_running(void)
{
    return s_running;
}

esp_err_t usb_mtp_init(void)
{
    if (s_running) {
        ESP_LOGW(TAG, "Already running");
        return ESP_OK;
    }

    /* The card stays mounted on the ESP; MTP works through the VFS. */
    s_we_mounted = false;
    if (!sd_card_is_mounted()) {
        esp_err_t ret = sd_card_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SD card init failed: %s", esp_err_to_name(ret));
            return ret;
        }
        s_we_mounted = true;
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    session_reset();

    const tinyusb_config_t tusb_cfg = {
        .task = {
            .size     = 8192,  /* callbacks do file system work in this task */
            .priority = 5,
            .xCoreID  = 0,
        },
        .descriptor = {
            .device            = &s_device,
            .string            = s_strings,
            .string_count      = STR_COUNT,
            .full_speed_config = s_fs_cfg,
        },
        .event_cb = usb_event_cb,
    };
    esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB driver install failed: %s", esp_err_to_name(ret));
        if (s_we_mounted)
            sd_card_deinit();
        s_we_mounted = false;
        return ret;
    }

    s_running = true;
    ESP_LOGI(TAG, "USB MTP ready - SD card shared with host (no format)");
    return ESP_OK;
}

void usb_mtp_deinit(void)
{
    if (!s_running)
        return;

    tinyusb_driver_uninstall();  /* stops the TinyUSB task first */
    session_reset();             /* closes and removes half-written files */

    free(s_buf);
    s_buf = NULL;
    s_buf_cap = s_buf_len = 0;
    free(s_io);
    s_io = NULL;
    s_io_cap = 0;

    if (s_we_mounted)
        sd_card_deinit();
    s_we_mounted = false;

    s_running = false;
    ESP_LOGI(TAG, "USB MTP stopped");
}
