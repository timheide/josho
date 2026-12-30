/*
 * WiFi Files (menu name; the component is still called wifi_usb_stick): file manager for the SD card in the browser.
 *
 * The page (www/files.html, embedded in the firmware) is a small
 * single-page app. It talks to this server:
 *
 *   GET  /files                      the page
 *   GET  /api/info                   file system, read-only flag, space
 *   GET  /api/list?dir=/a            directory listing (JSON, streamed)
 *   POST /api/upload?path=/a/b&mtime=N   request body = file content
 *   POST /api/mkdir?path=/a/b
 *   POST /api/rename?from=/a&to=/b
 *   POST /api/delete?path=/a         files and folders (recursive)
 *   GET  /file/a/b[?view=1]          download, or show in the browser
 *
 * Every request needs the web login (wifi_manager). Paths are relative to
 * the card root, percent-encoded UTF-8.
 */
#include "wifi_usb_stick.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_card.h"
#include "tft_display.h"
#include "wifi_manager.h"

static const char *TAG = "WiFi_USB_Stick";

#define PATH_MAX_LEN   512      /* card-relative path, decoded */
#define FULL_MAX_LEN   (PATH_MAX_LEN + sizeof(SD_CARD_MOUNT_POINT))
#define IO_BUF_SIZE    32768    /* upload / download buffer */
#define LIST_BUF_SIZE  4096
#define RM_MAX_DEPTH   16

extern const char files_html_start[] asm("_binary_files_html_start");
extern const char files_html_end[]   asm("_binary_files_html_end");

static httpd_handle_t s_server;

/* ---- small helpers ---- */

static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

static esp_err_t ok_json(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

/* Percent-decodes in place. '+' stays a plus: the page uses
 * encodeURIComponent, which writes spaces as %20. */
static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (s[0] == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            *o++ = (char)(hexval(s[1]) * 16 + hexval(s[2]));
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

/* Accepts "/", "/a", "/a/b": absolute, no "." or ".." parts, no
 * backslash or control characters. Removes trailing slashes. */
static bool path_ok(char *p)
{
    size_t len = strlen(p);
    if (p[0] != '/' || len >= PATH_MAX_LEN)
        return false;
    while (len > 1 && p[len - 1] == '/')
        p[--len] = '\0';
    for (const char *s = p; *s; s++) {
        if ((unsigned char)*s < 0x20 || *s == '\\')
            return false;
        if (*s == '/') {
            const char *part = s + 1;
            size_t n = strcspn(part, "/");
            if (n == 0 && part[0] != '\0')
                return false; /* "//" */
            if ((n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.'))
                return false;
        }
    }
    return true;
}

/* Reads one query parameter, decodes and checks it as a path and writes
 * the absolute VFS path ("/sdcard/a/b") to full. */
static bool query_path(httpd_req_t *req, const char *key, char *full)
{
    bool ok = false;
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0)
        return false;
    char *q = malloc(qlen + 1);
    char *val = malloc(qlen + 1);
    if (q && val && httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK &&
        httpd_query_key_value(q, key, val, qlen + 1) == ESP_OK) {
        url_decode(val);
        if (path_ok(val)) {
            snprintf(full, FULL_MAX_LEN, "%s%s", SD_CARD_MOUNT_POINT, strcmp(val, "/") ? val : "");
            ok = true;
        }
    }
    free(q);
    free(val);
    return ok;
}

static bool query_long(httpd_req_t *req, const char *key, long long *out)
{
    char q[160], val[24];
    if (httpd_req_get_url_query_len(req) >= sizeof(q) ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, key, val, sizeof(val)) != ESP_OK)
        return false;
    *out = atoll(val);
    return true;
}

/* Common checks. Changing requests must carry the X-Josho header: a
 * foreign web page cannot set it, so it cannot delete files through the
 * browser's saved login. */
static bool allow(httpd_req_t *req, bool changes)
{
    if (!wifi_mgr_http_auth(req))
        return false;
    if (changes && httpd_req_get_hdr_value_len(req, "X-Josho") == 0) {
        fail(req, "403 Forbidden", "Missing X-Josho header");
        return false;
    }
    if (!sd_card_is_mounted()) {
        fail(req, "503 Service Unavailable", "No usable SD card");
        return false;
    }
    if (changes && sd_card_is_read_only()) {
        fail(req, "403 Forbidden", "The card is mounted read-only");
        return false;
    }
    return true;
}

static const char *errno_text(void)
{
    switch (errno) {
    case ENOSPC: return "The card is full";
    case EEXIST: return "That name already exists";
    case ENOENT: return "Not found";
    case EROFS:
    case EACCES: return "The card is read-only";
    case ENOTEMPTY: return "The folder is not empty";
    case ENAMETOOLONG: return "The name is too long";
    default: return "The card reported an error";
    }
}

/* off_t has 32 bits here; sizes from 2 to 4 GB arrive as negative values. */
static unsigned long long file_size(const struct stat *st)
{
    return (unsigned long long)(uint32_t)st->st_size;
}

/* ---- page and info ---- */

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/files");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t page_handler(httpd_req_t *req)
{
    if (!wifi_mgr_http_auth(req))
        return ESP_OK;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    /* EMBED_TXTFILES appends a NUL */
    return httpd_resp_send(req, files_html_start, files_html_end - files_html_start - 1);
}

static esp_err_t info_handler(httpd_req_t *req)
{
    if (!wifi_mgr_http_auth(req))
        return ESP_OK;
    char st[32], out[200];
    uint64_t total = 0, free_b = 0;
    bool mounted = sd_card_is_mounted();
    if (mounted)
        sd_card_get_space(&total, &free_b);
    sd_card_status_text(st, sizeof(st));
    snprintf(out, sizeof(out),
             "{\"mounted\":%s,\"ro\":%s,\"fs\":\"%s\",\"total\":%llu,\"free\":%llu}",
             mounted ? "true" : "false",
             (mounted && sd_card_is_read_only()) ? "true" : "false",
             st, (unsigned long long)total, (unsigned long long)free_b);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* ---- listing ---- */

/* Appends s as JSON string content. Returns the new length. */
static size_t json_escape(char *out, size_t pos, const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[pos++] = '\\';
            out[pos++] = (char)c;
        } else if (c < 0x20) {
            pos += (size_t)sprintf(out + pos, "\\u%04x", c);
        } else {
            out[pos++] = (char)c;
        }
    }
    return pos;
}

static esp_err_t list_handler(httpd_req_t *req)
{
    if (!allow(req, false))
        return ESP_OK;

    char *full = malloc(FULL_MAX_LEN + 260);
    char *out = malloc(LIST_BUF_SIZE);
    if (!full || !out) {
        free(full);
        free(out);
        return fail(req, "500 Internal Server Error", "Out of memory");
    }
    DIR *dir = NULL;
    if (!query_path(req, "dir", full)) {
        fail(req, "400 Bad Request", "Invalid path");
    } else if ((dir = opendir(full)) == NULL) {
        fail(req, "404 Not Found", "Folder not found");
    }
    if (!dir) {
        free(full);
        free(out);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    size_t dlen = strlen(full);
    size_t pos = (size_t)sprintf(out, "{\"items\":[");
    bool first = true;
    esp_err_t err = ESP_OK;
    struct dirent *e;
    while (err == ESP_OK && (e = readdir(dir)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        size_t nlen = strlen(e->d_name);
        if (nlen > 255)
            continue;
        struct stat st = { 0 };
        snprintf(full + dlen, 258, "/%s", e->d_name);
        bool is_dir = (e->d_type == DT_DIR);
        if (stat(full, &st) == 0)
            is_dir = S_ISDIR(st.st_mode);

        /* worst case: every byte becomes \u00xx, plus the fields */
        if (pos + nlen * 6 + 80 > LIST_BUF_SIZE) {
            err = httpd_resp_send_chunk(req, out, (ssize_t)pos);
            pos = 0;
        }
        pos += (size_t)sprintf(out + pos, "%s{\"n\":\"", first ? "" : ",");
        pos = json_escape(out, pos, e->d_name);
        pos += (size_t)sprintf(out + pos, "\",\"d\":%d,\"s\":%llu,\"t\":%lld}",
                               is_dir ? 1 : 0, is_dir ? 0ULL : file_size(&st),
                               (long long)st.st_mtime);
        first = false;
    }
    closedir(dir);
    if (err == ESP_OK) {
        pos += (size_t)sprintf(out + pos, "]}");
        err = httpd_resp_send_chunk(req, out, (ssize_t)pos);
    }
    if (err == ESP_OK)
        err = httpd_resp_send_chunk(req, NULL, 0);
    free(full);
    free(out);
    return err;
}

/* ---- download ---- */

typedef struct {
    const char *ext;
    const char *type;
    bool inline_ok; /* safe to show in the browser */
} mime_t;

static const mime_t s_mime[] = {
    { "txt", "text/plain; charset=utf-8", true },  { "log", "text/plain; charset=utf-8", true },
    { "md", "text/plain; charset=utf-8", true },   { "csv", "text/plain; charset=utf-8", true },
    { "json", "text/plain; charset=utf-8", true }, { "ini", "text/plain; charset=utf-8", true },
    { "jpg", "image/jpeg", true },  { "jpeg", "image/jpeg", true },
    { "png", "image/png", true },   { "gif", "image/gif", true },
    { "webp", "image/webp", true }, { "bmp", "image/bmp", true },
    { "pdf", "application/pdf", true },
    { "mp3", "audio/mpeg", true },  { "wav", "audio/wav", true },
    { "ogg", "audio/ogg", true },   { "m4a", "audio/mp4", true },
    { "mp4", "video/mp4", true },   { "webm", "video/webm", true },
    { "zip", "application/zip", false },
};

static const mime_t *mime_for(const char *path)
{
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    if (!dot || (slash && dot < slash))
        return NULL;
    for (size_t i = 0; i < sizeof(s_mime) / sizeof(s_mime[0]); i++) {
        if (strcasecmp(dot + 1, s_mime[i].ext) == 0)
            return &s_mime[i];
    }
    return NULL;
}

static esp_err_t send_all(httpd_req_t *req, const char *buf, size_t len)
{
    while (len > 0) {
        int n = httpd_send(req, buf, len);
        if (n <= 0)
            return ESP_FAIL;
        buf += n;
        len -= (size_t)n;
    }
    return ESP_OK;
}

/* The response is written by hand so it can carry Content-Length: the
 * browser then shows progress and remaining time. httpd_resp_send_chunk
 * would switch to chunked encoding without a total size. */
static esp_err_t download_handler(httpd_req_t *req)
{
    if (!allow(req, false))
        return ESP_OK;

    char *full = malloc(FULL_MAX_LEN);
    size_t ulen = strlen(req->uri);
    char *rel = malloc(ulen + 1);
    if (!full || !rel) {
        free(full);
        free(rel);
        return fail(req, "500 Internal Server Error", "Out of memory");
    }
    memcpy(rel, req->uri + strlen("/file"), ulen + 1 - strlen("/file"));
    char *query = strchr(rel, '?');
    bool view = query && strstr(query, "view=1");
    if (query)
        *query = '\0';
    url_decode(rel);

    struct stat st;
    int fd = -1;
    if (!path_ok(rel)) {
        fail(req, "400 Bad Request", "Invalid path");
    } else {
        snprintf(full, FULL_MAX_LEN, "%s%s", SD_CARD_MOUNT_POINT, rel);
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode) || (fd = open(full, O_RDONLY)) < 0)
            fail(req, "404 Not Found", "File not found");
    }
    if (fd < 0) {
        free(full);
        free(rel);
        return ESP_OK;
    }

    const mime_t *m = mime_for(rel);
    unsigned long long remaining = file_size(&st);
    char *buf = malloc(IO_BUF_SIZE);
    esp_err_t err = buf ? ESP_OK : ESP_FAIL;
    if (buf) {
        int n = snprintf(buf, 512,
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: %s\r\n"
                         "Content-Length: %llu\r\n"
                         "Content-Disposition: %s\r\n"
                         "X-Content-Type-Options: nosniff\r\n"
                         "\r\n",
                         m ? m->type : "application/octet-stream", remaining,
                         (view && m && m->inline_ok) ? "inline" : "attachment");
        err = send_all(req, buf, (size_t)n);
    }
    ESP_LOGI(TAG, "Download %s (%llu bytes)", rel, remaining);
    while (err == ESP_OK && remaining > 0) {
        size_t want = remaining > IO_BUF_SIZE ? IO_BUF_SIZE : (size_t)remaining;
        ssize_t got = read(fd, buf, want);
        if (got <= 0) {
            ESP_LOGE(TAG, "Read failed with %llu bytes left", remaining);
            err = ESP_FAIL;
            break;
        }
        err = send_all(req, buf, (size_t)got);
        remaining -= (unsigned long long)got;
    }
    close(fd);
    free(buf);
    free(full);
    free(rel);
    /* ESP_FAIL closes the connection: the length promised above was not
     * delivered, so the browser must see the download as broken. */
    return err;
}

/* ---- changes ---- */

static esp_err_t upload_handler(httpd_req_t *req)
{
    /* A refused upload closes the connection (ESP_FAIL): its body is
     * still on the way and must not be read as the next request. */
    if (!allow(req, true))
        return ESP_FAIL;

    char *full = malloc(FULL_MAX_LEN);
    char *buf = malloc(IO_BUF_SIZE);
    int fd = -1;
    const char *why = NULL;
    const char *status = "500 Internal Server Error";
    if (!full || !buf) {
        why = "Out of memory";
    } else if (!query_path(req, "path", full) || !strcmp(full, SD_CARD_MOUNT_POINT)) {
        why = "Invalid path";
        status = "400 Bad Request";
    } else if ((fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0664)) < 0) {
        why = errno_text();
    }
    if (why) {
        fail(req, status, why);
        free(full);
        free(buf);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Upload %s (%u bytes)", full, (unsigned)req->content_len);
    size_t remaining = req->content_len;
    bool lost = false;
    while (remaining > 0 && !why) {
        /* fill the buffer so the card gets large, aligned writes */
        size_t fill = 0;
        while (fill < IO_BUF_SIZE && remaining > 0) {
            size_t want = IO_BUF_SIZE - fill;
            if (want > remaining)
                want = remaining;
            int n = httpd_req_recv(req, buf + fill, want);
            if (n <= 0) {
                lost = true;
                break;
            }
            fill += (size_t)n;
            remaining -= (size_t)n;
        }
        if (lost)
            break;
        if (write(fd, buf, fill) != (ssize_t)fill)
            why = errno == ENOSPC ? "The card is full" : "Writing to the card failed";
    }
    if (close(fd) != 0 && !why && !lost)
        why = "Writing to the card failed";
    free(buf);

    if (lost || why) {
        ESP_LOGE(TAG, "Upload failed: %s", lost ? "connection lost" : why);
        unlink(full); /* no half files on the card */
        free(full);
        if (why)
            fail(req, "500 Internal Server Error", why);
        return ESP_FAIL;
    }

    long long mtime;
    if (query_long(req, "mtime", &mtime) && mtime > 0) {
        struct utimbuf t = { .actime = (time_t)mtime, .modtime = (time_t)mtime };
        utime(full, &t); /* keep the date of the original file */
    }
    free(full);
    return ok_json(req);
}

static esp_err_t mkdir_handler(httpd_req_t *req)
{
    if (!allow(req, true))
        return ESP_OK;
    char *full = malloc(FULL_MAX_LEN);
    if (!full)
        return fail(req, "500 Internal Server Error", "Out of memory");
    if (!query_path(req, "path", full) || !strcmp(full, SD_CARD_MOUNT_POINT))
        fail(req, "400 Bad Request", "Invalid path");
    else if (mkdir(full, 0775) != 0)
        fail(req, errno == EEXIST ? "409 Conflict" : "500 Internal Server Error", errno_text());
    else
        ok_json(req);
    free(full);
    return ESP_OK;
}

static esp_err_t rename_handler(httpd_req_t *req)
{
    if (!allow(req, true))
        return ESP_OK;
    char *from = malloc(FULL_MAX_LEN);
    char *to = malloc(FULL_MAX_LEN);
    struct stat st;
    if (!from || !to)
        fail(req, "500 Internal Server Error", "Out of memory");
    else if (!query_path(req, "from", from) || !query_path(req, "to", to) ||
             !strcmp(from, SD_CARD_MOUNT_POINT) || !strcmp(to, SD_CARD_MOUNT_POINT))
        fail(req, "400 Bad Request", "Invalid path");
    else if (stat(to, &st) == 0)
        fail(req, "409 Conflict", "That name already exists");
    else if (rename(from, to) != 0)
        fail(req, "500 Internal Server Error", errno_text());
    else
        ok_json(req);
    free(from);
    free(to);
    return ESP_OK;
}

/* Removes a file or a whole folder. path is a buffer of FULL_MAX_LEN + 260
 * bytes that is extended in place. The directory is reopened for every
 * entry: no file system has to cope with entries vanishing under an open
 * directory handle. */
static int remove_tree(char *path, int depth)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    if (depth >= RM_MAX_DEPTH) {
        errno = ENAMETOOLONG;
        return -1;
    }
    size_t len = strlen(path);
    for (;;) {
        DIR *dir = opendir(path);
        if (!dir)
            return -1;
        struct dirent *e;
        bool found = false;
        while ((e = readdir(dir)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            if (len + 1 + strlen(e->d_name) < FULL_MAX_LEN + 260) {
                snprintf(path + len, FULL_MAX_LEN + 260 - len, "/%s", e->d_name);
                found = true;
            }
            break;
        }
        closedir(dir);
        if (!found) {
            path[len] = '\0';
            if (e != NULL) { /* an entry whose path does not fit */
                errno = ENAMETOOLONG;
                return -1;
            }
            break;
        }
        int r = remove_tree(path, depth + 1);
        path[len] = '\0';
        if (r != 0)
            return r;
    }
    return rmdir(path);
}

static esp_err_t delete_handler(httpd_req_t *req)
{
    if (!allow(req, true))
        return ESP_OK;
    char *full = malloc(FULL_MAX_LEN + 260);
    if (!full)
        return fail(req, "500 Internal Server Error", "Out of memory");
    if (!query_path(req, "path", full) || !strcmp(full, SD_CARD_MOUNT_POINT)) {
        fail(req, "400 Bad Request", "Invalid path");
    } else {
        ESP_LOGI(TAG, "Delete %s", full);
        if (remove_tree(full, 0) != 0)
            fail(req, errno == ENOENT ? "404 Not Found" : "500 Internal Server Error", errno_text());
        else
            ok_json(req);
    }
    free(full);
    return ESP_OK;
}

/* ---- server ---- */

static esp_err_t start_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;
    config.recv_wait_timeout = 60;
    config.send_wait_timeout = 60;
    config.stack_size = 20480; /* file system calls run on this stack */
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        s_server = NULL;
        return ret;
    }

    static const httpd_uri_t routes[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = root_handler },
        { .uri = "/files",       .method = HTTP_GET,  .handler = page_handler },
        { .uri = "/api/info",    .method = HTTP_GET,  .handler = info_handler },
        { .uri = "/api/list",    .method = HTTP_GET,  .handler = list_handler },
        { .uri = "/api/upload",  .method = HTTP_POST, .handler = upload_handler },
        { .uri = "/api/mkdir",   .method = HTTP_POST, .handler = mkdir_handler },
        { .uri = "/api/rename",  .method = HTTP_POST, .handler = rename_handler },
        { .uri = "/api/delete",  .method = HTTP_POST, .handler = delete_handler },
        { .uri = "/file/*",      .method = HTTP_GET,  .handler = download_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++)
        httpd_register_uri_handler(s_server, &routes[i]);
    return ESP_OK;
}

esp_err_t wifi_usb_stick_init(void)
{
    ESP_LOGI(TAG, "Starting WiFi USB Stick");

    if (sd_card_init() != ESP_OK)
        ESP_LOGW(TAG, "No usable SD card; the page will say so");

    /* Network: saved WiFi if possible, otherwise the stick's own hotspot */
    wifi_mgr_display_connecting();
    esp_err_t ret = wifi_mgr_start(WIFI_MGR_PREFER_STA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WiFi: %s", esp_err_to_name(ret));
        sd_card_deinit();
        tft_ui_title("WiFi Files");
        tft_display_println("WiFi start failed!", THEME_ERR);
        tft_ui_action("Back");
        return ret;
    }

    ret = start_server();
    if (ret != ESP_OK)
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(ret));

    /* Summary screen (80 px high: keep it to ~8 lines) */
    tft_ui_title("WiFi Files");
    wifi_mgr_display_info("/files");

    /* SD card: size and file system in one line */
    char st[24], sd_msg[40];
    sdmmc_card_t *card = sd_card_get_card_info();
    if (card && sd_card_is_mounted()) {
        uint64_t mb = ((uint64_t)card->csd.capacity) * card->csd.sector_size / (1024 * 1024);
        if (mb >= 1024)
            snprintf(sd_msg, sizeof(sd_msg), "SD %.1fG %s", mb / 1024.0, sd_card_status_text(st, sizeof(st)));
        else
            snprintf(sd_msg, sizeof(sd_msg), "SD %lluM %s", mb, sd_card_status_text(st, sizeof(st)));
        tft_display_println(sd_msg, THEME_OK);
    } else {
        snprintf(sd_msg, sizeof(sd_msg), "SD: %s", sd_card_status_text(st, sizeof(st)));
        tft_display_println(sd_msg, THEME_WARN);
    }

    wifi_mgr_display_login();
    tft_ui_action("Exit");
    return ESP_OK;
}

void wifi_usb_stick_deinit(void)
{
    ESP_LOGI(TAG, "Stopping WiFi USB Stick");
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    wifi_mgr_stop();
    sd_card_deinit();

    tft_display_println("WiFi Files stopped", THEME_TEXT);
    vTaskDelay(pdMS_TO_TICKS(1000));
}
