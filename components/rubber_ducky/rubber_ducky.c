/*
 * Rubber Ducky component – ESP-IDF port of the Arduino rubber_ducky sketch.
 *
 * The app has a small home menu, driven by the one button (click = next
 * entry, hold = select):
 *   WiFi Ducky      web UI (type, run commands, manage scripts on SD and
 *                   on the stick's own storage) in the saved WiFi or the
 *                   stick's hotspot
 *   Run from SD     pick a .txt/.dd script on the SD card and run it now
 *   Run from stick  pick a script in the stick's internal storage and run it
 *   Standby         do nothing on start
 *   Exit            leave the app
 *
 * The last choice is remembered (NVS) and is what happens automatically
 * when the app starts – including when it is the "Boot to App" target. So
 * "Run from …" plus "Boot to App" makes the script type itself the moment
 * the stick is plugged in. After a run a hold returns to the home menu to
 * change the setting.
 *
 * Internal storage: a FAT partition ("storage") mounted at /ext, so a
 * payload can run without an SD card. Scripts get there by "copy to stick"
 * in the web UI.
 *
 * DuckyScript: PRINT, PRINTLN, GUI, HOLD, RELEASE, DELAY.
 */

#include "rubber_ducky.h"
#include "tft_display.h"
#include "sd_card.h"
#include "wifi_manager.h"
#include "app_input.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

/* USB HID keyboard via esp_tinyusb */
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "class/hid/hid_device.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>

static const char *TAG = "RubberDucky";

#define RD_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define RD_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#define RD_LOGE(fmt, ...) ESP_LOGE(TAG, fmt, ##__VA_ARGS__)

/* ── Internal storage (stick's own space) ────────────────────────────────── */
#define STICK_BASE   "/ext"
#define SD_BASE      SD_CARD_MOUNT_POINT     /* "/sdcard" */

static wl_handle_t s_wl = WL_INVALID_HANDLE;

static bool stick_mount(void) {
    if (s_wl != WL_INVALID_HANDLE) return true;
    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 4,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
    };
    esp_err_t e = esp_vfs_fat_spiflash_mount_rw_wl(STICK_BASE, "storage", &cfg, &s_wl);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "Stick storage mount failed: %s", esp_err_to_name(e));
        s_wl = WL_INVALID_HANDLE;
        return false;
    }
    return true;
}

static void stick_unmount(void) {
    if (s_wl != WL_INVALID_HANDLE) {
        esp_vfs_fat_spiflash_unmount_rw_wl(STICK_BASE, s_wl);
        s_wl = WL_INVALID_HANDLE;
    }
}

static bool stick_ready(void) { return s_wl != WL_INVALID_HANDLE; }

/* ── Settings: what happens when the app starts ──────────────────────────── */
typedef enum { RD_MODE_OFF = 0, RD_MODE_WIFI, RD_MODE_RUN } rd_mode_t;
typedef enum { RD_SRC_SD = 0, RD_SRC_STICK } rd_src_t;

#define RD_NVS_NS   "ducky"
#define RD_NAME_MAX 63

static rd_mode_t s_mode = RD_MODE_OFF;
static rd_src_t  s_src  = RD_SRC_SD;
static char      s_path[RD_NAME_MAX + 1];   /* file name within the source */

static void settings_load(void) {
    nvs_handle_t h;
    if (nvs_open(RD_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t m = RD_MODE_OFF, src = RD_SRC_SD;
    nvs_get_u8(h, "mode", &m);
    nvs_get_u8(h, "src", &src);
    size_t len = sizeof(s_path);
    if (nvs_get_str(h, "path", s_path, &len) != ESP_OK) s_path[0] = 0;
    nvs_close(h);
    s_mode = (m <= RD_MODE_RUN) ? (rd_mode_t)m : RD_MODE_OFF;
    s_src  = (src == RD_SRC_STICK) ? RD_SRC_STICK : RD_SRC_SD;
}

static void settings_save(void) {
    nvs_handle_t h;
    if (nvs_open(RD_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "mode", (uint8_t)s_mode);
    nvs_set_u8(h, "src", (uint8_t)s_src);
    nvs_set_str(h, "path", s_path);
    nvs_commit(h);
    nvs_close(h);
}

/* ── Internal state ──────────────────────────────────────────────────────── */
static bool            s_running = false;
static bool            s_hid_up  = false;
static httpd_handle_t  s_server  = NULL;

/* RD_SCRIPT: what to do with the picked script. RD_BUSY: countdown or a
 * script typing; the worker task owns the screen and any press stops it. */
typedef enum { RD_HOME, RD_PICK, RD_SCRIPT, RD_WIFI, RD_BUSY, RD_RESULT } rd_screen_t;
static volatile rd_screen_t s_screen = RD_HOME;

/* Home menu */
enum { HOME_WIFI, HOME_RUN_SD, HOME_RUN_STICK, HOME_STANDBY, HOME_EXIT, HOME_COUNT };
static const char *s_home_labels[HOME_COUNT] = {
    "WiFi Ducky", "Run from SD", "Run from stick", "Standby", "Exit"
};
static int s_home_sel = 0;

/* File picker */
#define PICK_MAX 32
static char s_pick[PICK_MAX][RD_NAME_MAX + 1];
static int  s_pick_count = 0;
static int  s_pick_sel = 0;        /* 0..count: count == "Back" */
static int  s_pick_off = 0;        /* first visible row */
static bool s_pick_stick = false;

/* Picked script: run it once, or make it the start action */
enum { SCRIPT_RUN, SCRIPT_ON_START, SCRIPT_BACK, SCRIPT_COUNT };
static const char *s_script_labels[SCRIPT_COUNT] = {
    "Run now", "Run on every start", "< Back"
};
static int s_script_sel = 0;

/* The script the worker runs for the button (name within the source) */
static rd_src_t s_run_src;
static char     s_run_name[RD_NAME_MAX + 1];
#define AUTOSTART_COUNTDOWN_S 3

/* ── HID keycodes for DuckyScript ────────────────────────────────────────── */
static const char *s_key_names[] = {
    "a","b","c","d","e","f","g","h","i","j","k","l","m",
    "n","o","p","q","r","s","t","u","v","w","x","y","z",
    "0","1","2","3","4","5","6","7","8","9",
    "SPACE","BACKSPACE","TAB","ENTER","CTRL","ALT","SHIFT","DEL",
    "F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12",
    "RIGHT","LEFT","DOWN","UP"
};
static const uint8_t s_key_codes[] = {
    0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,
    0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,
    0x27,0x1e,0x1f,0x20,0x21,0x22,0x23,0x24,0x25,0x26,
    0x2c,0x2a,0x2b,0x28,0xe0,0xe2,0xe1,0x4c,
    0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40,0x41,0x42,0x43,0x44,0x45,
    0x4e,0x4f,0x50,0x51
};
#define KEY_TABLE_LEN  (sizeof(s_key_codes) / sizeof(s_key_codes[0]))

#ifndef HID_KEY_GUI_LEFT
#define HID_KEY_GUI_LEFT  0xe3
#endif

/* ── HID helpers ─────────────────────────────────────────────────────────── */

/* Set when the app is stopping, so a script does not keep the worker
 * past tinyusb_driver_uninstall(). */
static volatile bool s_abort;
/* Set by a button press while a script started with the button runs (or
 * counts down): stop typing, the app stays open. */
static volatile bool s_cancel;
/* The press that stopped a script must not also act on the screen that
 * follows: its click or hold is dropped. */
static bool s_swallow_press;
static SemaphoreHandle_t s_hid_mu;

static inline bool stop_requested(void) { return s_abort || s_cancel; }

static void delay_ms(int ms) {
    while (ms > 0 && !stop_requested()) {
        int step = ms > 50 ? 50 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}

/* The host has to finish SetConfiguration before a report can land.
 * Until then tud_hid_ready() stays false and the key is dropped. */
static bool hid_wait_ready(void) {
    for (int i = 0; i < 300 && !tud_mounted() && !stop_requested(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (stop_requested() || !tud_mounted()) return false;
    for (int i = 0; i < 50 && !tud_hid_ready() && !stop_requested(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return !stop_requested() && tud_hid_ready();
}

static void hid_press_raw(uint8_t modifier, uint8_t keycode) {
    if (stop_requested() || !hid_wait_ready()) {
        if (!stop_requested()) RD_LOGW("USB keyboard not ready");
        return;
    }
    uint8_t keycodes[6] = {keycode, 0, 0, 0, 0, 0};
    if (!tud_hid_keyboard_report(0, modifier, keycodes)) return;
    delay_ms(20);
    if (stop_requested() || !hid_wait_ready()) return;
    tud_hid_keyboard_report(0, 0, NULL);
    delay_ms(20);
}

static bool ascii_to_hid(char c, uint8_t *keycode, uint8_t *modifier) {
    uint8_t kc = 0, mod = 0;

    if (c >= 'a' && c <= 'z') {
        kc = 0x04 + (c - 'a');
    } else if (c >= 'A' && c <= 'Z') {
        kc  = 0x04 + (c - 'A');
        mod = 0x02;
    } else if (c >= '1' && c <= '9') {
        kc = 0x1e + (c - '1');
    } else if (c == '0') {
        kc = 0x27;
    } else {
        switch (c) {
        case ' ':  kc = 0x2c; break;
        case '\n': kc = 0x28; break;
        case '\r': kc = 0x28; break;
        case '\t': kc = 0x2b; break;
        case '!': kc = 0x1e; mod = 0x02; break;
        case '@': kc = 0x1f; mod = 0x02; break;
        case '#': kc = 0x20; mod = 0x02; break;
        case '$': kc = 0x21; mod = 0x02; break;
        case '%': kc = 0x22; mod = 0x02; break;
        case '^': kc = 0x23; mod = 0x02; break;
        case '&': kc = 0x24; mod = 0x02; break;
        case '*': kc = 0x25; mod = 0x02; break;
        case '(': kc = 0x26; mod = 0x02; break;
        case ')': kc = 0x27; mod = 0x02; break;
        case '-':  kc = 0x2d; break;
        case '_':  kc = 0x2d; mod = 0x02; break;
        case '=':  kc = 0x2e; break;
        case '+':  kc = 0x2e; mod = 0x02; break;
        case '[':  kc = 0x2f; break;
        case '{':  kc = 0x2f; mod = 0x02; break;
        case ']':  kc = 0x30; break;
        case '}':  kc = 0x30; mod = 0x02; break;
        case '\\': kc = 0x31; break;
        case '|':  kc = 0x31; mod = 0x02; break;
        case ';':  kc = 0x33; break;
        case ':':  kc = 0x33; mod = 0x02; break;
        case '\'': kc = 0x34; break;
        case '"':  kc = 0x34; mod = 0x02; break;
        case '`':  kc = 0x35; break;
        case '~':  kc = 0x35; mod = 0x02; break;
        case ',':  kc = 0x36; break;
        case '<':  kc = 0x36; mod = 0x02; break;
        case '.':  kc = 0x37; break;
        case '>':  kc = 0x37; mod = 0x02; break;
        case '/':  kc = 0x38; break;
        case '?':  kc = 0x38; mod = 0x02; break;
        default:   return false;
        }
    }

    *keycode  = kc;
    *modifier = mod;
    return true;
}

static void hid_type_string(const char *text) {
    if (!text) return;
    for (size_t i = 0; text[i] && !stop_requested(); i++) {
        uint8_t keycode = 0, modifier = 0;
        if (ascii_to_hid(text[i], &keycode, &modifier)) {
            hid_press_raw(modifier, keycode);
        }
    }
}

static uint8_t lookup_key(const char *token) {
    for (size_t i = 0; i < KEY_TABLE_LEN; i++) {
        if (strcasecmp(s_key_names[i], token) == 0) {
            return s_key_codes[i];
        }
    }
    return 0;
}

/* ── DuckyScript parser ───────────────────────────────────────────────────── */

static void ducky_parse(const char *script) {
    if (!script) return;

    char *buf = strdup(script);
    if (!buf) return;

    char *saveptr = NULL;
    char *line = strtok_r(buf, "\n", &saveptr);

    while (line && !stop_requested()) {
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\r') {
            line[len - 1] = '\0';
        }

        if (strncmp(line, "GUI ", 4) == 0) {
            const char *key_token = line + 4;
            uint8_t kc = lookup_key(key_token);
            if (kc) {
                if (!hid_wait_ready()) {
                    RD_LOGW("USB keyboard not ready");
                } else {
                    uint8_t keycodes[6] = {kc, 0, 0, 0, 0, 0};
                    tud_hid_keyboard_report(0, 0x08 /* Left GUI */, keycodes);
                    delay_ms(50);
                    if (!stop_requested() && hid_wait_ready())
                        tud_hid_keyboard_report(0, 0, NULL);
                    delay_ms(20);
                }
            }
        } else if (strcmp(line, "GUI") == 0) {
            hid_press_raw(0x08, 0);
        } else if (strncmp(line, "PRINT ", 6) == 0) {
            hid_type_string(line + 6);
        } else if (strncmp(line, "PRINTLN ", 8) == 0) {
            hid_type_string(line + 8);
            hid_press_raw(0, 0x28); /* Enter */
        } else if (strncmp(line, "DELAY ", 6) == 0) {
            int ms = atoi(line + 6);
            if (ms > 0) delay_ms(ms);
        } else if (strncmp(line, "HOLD ", 5) == 0) {
            uint8_t kc = lookup_key(line + 5);
            if (kc && hid_wait_ready()) {
                uint8_t keycodes[6] = {kc, 0, 0, 0, 0, 0};
                tud_hid_keyboard_report(0, 0, keycodes);
                delay_ms(20);
            }
        } else if (strcmp(line, "RELEASE") == 0) {
            if (hid_wait_ready()) {
                tud_hid_keyboard_report(0, 0, NULL);
                delay_ms(20);
            }
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }

    free(buf);
}

/* Classic demo payload: open the Windows "Run" dialog and launch a browser. */
static void ducky_rickroll(void) {
    hid_press_raw(0x08, 0);          /* tap Left GUI (release-all) */
    delay_ms(500);
    hid_type_string("web");
    hid_press_raw(0, 0x28);          /* Enter */
    delay_ms(1000);
    hid_type_string("https://www.youtube.com/watch?v=dQw4w9WgXcQ");
    hid_press_raw(0, 0x28);          /* Enter */
}

/* ── Script files ────────────────────────────────────────────────────────── */

/* Read a whole script file (absolute VFS path) and run it. */
static bool run_script_abs(const char *abs) {
    FILE *f = fopen(abs, "r");
    if (!f) {
        RD_LOGW("Cannot open script: %s (errno %d)", abs, errno);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 64 * 1024) {
        RD_LOGW("Script too large or empty: %ld", size);
        fclose(f);
        return false;
    }
    char *buf = malloc(size + 1);
    if (!buf) { fclose(f); return false; }
    size_t rd = fread(buf, 1, size, f);
    buf[rd] = '\0';
    fclose(f);
    RD_LOGI("Running script %s (%ld bytes)", abs, size);
    ducky_parse(buf);
    free(buf);
    return true;
}

/* All typing happens in the worker: web requests queue work here and
 * return at once, and the button queues JOB_UI_RUN / JOB_UI_AUTOSTART so
 * the button task stays free to stop the script. */
typedef enum { JOB_TYPE, JOB_SCRIPT, JOB_RICK, JOB_FILE, JOB_UI_RUN, JOB_UI_AUTOSTART } job_kind_t;

static void run_from_button(const char *abs, bool countdown);

typedef struct {
    job_kind_t kind;
    char *text;
} rd_job_t;

static QueueHandle_t s_jobs;
static TaskHandle_t s_worker;
static volatile bool s_worker_alive;

static void hid_lock(void) {
    if (s_hid_mu) xSemaphoreTake(s_hid_mu, portMAX_DELAY);
}

static void hid_unlock(void) {
    if (s_hid_mu) xSemaphoreGive(s_hid_mu);
}

static void rd_worker(void *arg) {
    (void)arg;
    rd_job_t job;
    while (!s_abort) {
        if (xQueueReceive(s_jobs, &job, pdMS_TO_TICKS(200)) != pdTRUE) continue;
        if (!s_abort) {
            /* a stop that came too late for the last button run must not
             * silence a web request */
            if (job.kind != JOB_UI_RUN && job.kind != JOB_UI_AUTOSTART)
                s_cancel = false;
            hid_lock();
            switch (job.kind) {
            case JOB_TYPE:   hid_type_string(job.text); break;
            case JOB_SCRIPT: ducky_parse(job.text); break;
            case JOB_RICK:   ducky_rickroll(); break;
            case JOB_FILE:   run_script_abs(job.text); break;
            case JOB_UI_RUN:       run_from_button(job.text, false); break;
            case JOB_UI_AUTOSTART: run_from_button(job.text, true); break;
            }
            hid_unlock();
        }
        free(job.text);
    }
    s_worker_alive = false;
    vTaskSuspend(NULL);
}

static bool enqueue_job(job_kind_t kind, const char *text) {
    if (!s_jobs || s_abort) return false;
    rd_job_t job = { .kind = kind, .text = NULL };
    if (text) {
        job.text = strdup(text);
        if (!job.text) return false;
    }
    if (xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        free(job.text);
        RD_LOGW("Typing queue full");
        return false;
    }
    return true;
}

static void worker_start(void) {
    s_abort = false;
    s_cancel = false;
    if (!s_hid_mu) s_hid_mu = xSemaphoreCreateMutex();
    if (!s_jobs) s_jobs = xQueueCreate(8, sizeof(rd_job_t));
    if (!s_jobs || !s_hid_mu) {
        RD_LOGE("Typing queue failed");
        return;
    }
    s_worker_alive = true;
    if (xTaskCreate(rd_worker, "rd_type", 6144, NULL, 5, &s_worker) != pdPASS) {
        s_worker_alive = false;
        s_worker = NULL;
        RD_LOGE("Typing task failed");
    }
}

static void worker_stop(void) {
    s_abort = true;
    for (int i = 0; i < 100 && s_worker_alive; i++)
        vTaskDelay(pdMS_TO_TICKS(20));
    if (s_worker) {
        vTaskDelete(s_worker);
        s_worker = NULL;
    }
    s_worker_alive = false;
    if (s_jobs) {
        rd_job_t job;
        while (xQueueReceive(s_jobs, &job, 0) == pdTRUE) free(job.text);
        vQueueDelete(s_jobs);
        s_jobs = NULL;
    }
    if (s_hid_mu) {
        vSemaphoreDelete(s_hid_mu);
        s_hid_mu = NULL;
    }
}

static void make_abs(char *out, size_t n, rd_src_t src, const char *name) {
    const char *base = (src == RD_SRC_STICK) ? STICK_BASE : SD_BASE;
    const char *slash = (name[0] == '/') ? "" : "/";
    snprintf(out, n, "%s%s%s", base, slash, name);
}

/* Fill the picker list with .txt/.dd files in the given source. */
static void pick_fill(bool stick) {
    s_pick_count = 0;
    s_pick_sel = 0;
    s_pick_off = 0;
    s_pick_stick = stick;
    DIR *d = opendir(stick ? STICK_BASE : SD_BASE);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && s_pick_count < PICK_MAX) {
        if (e->d_type == DT_DIR) continue;
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || (strcasecmp(dot, ".txt") && strcasecmp(dot, ".dd"))) continue;
        strncpy(s_pick[s_pick_count], e->d_name, RD_NAME_MAX);
        s_pick[s_pick_count][RD_NAME_MAX] = 0;
        s_pick_count++;
    }
    closedir(d);
}

/* Copy a file from SD to the stick's storage (same base name). */
static bool copy_sd_to_stick(const char *name) {
    if (!stick_ready()) return false;
    char src[320], dst[320];
    make_abs(src, sizeof(src), RD_SRC_SD, name);
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    snprintf(dst, sizeof(dst), "%s/%s", STICK_BASE, base);
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[1024];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    fclose(in);
    fclose(out);
    if (!ok) remove(dst);
    return ok;
}

/* ── Web login ───────────────────────────────────────────────────────────── */

static bool check_auth(httpd_req_t *req) {
    return wifi_mgr_http_auth(req);
}

/* Every action is a plain link or form to /get, and the browser sends the
 * saved login with it, also when a foreign web page points there. So the
 * page carries a random token, new at every start of the web UI, and /get
 * only acts with it: a foreign page cannot read ours to learn the token. */
static char s_web_token[17];

static void web_token_new(void) {
    snprintf(s_web_token, sizeof(s_web_token), "%08lx%08lx",
             (unsigned long)esp_random(), (unsigned long)esp_random());
}

static bool web_token_ok(const char *given) {
    unsigned char diff = 0;
    if (!s_web_token[0] || strlen(given) != strlen(s_web_token)) return false;
    for (size_t i = 0; s_web_token[i]; i++)
        diff |= (unsigned char)(given[i] ^ s_web_token[i]);
    return diff == 0;
}

/* ── Web helpers ─────────────────────────────────────────────────────────── */

/* Form values arrive as application/x-www-form-urlencoded: space is '+',
 * everything else that is not unreserved is %HH. The httpd helper does
 * not decode that. */
static void url_decode(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '+') {
            *w++ = ' ';
            r++;
        } else if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static bool query_get(const char *qs, const char *key, char *out, size_t n) {
    if (httpd_query_key_value(qs, key, out, n) != ESP_OK) return false;
    url_decode(out);
    return true;
}

static bool url_encode_to(char *out, size_t cap, const char *s) {
    size_t pos = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') {
            if (pos + 1 >= cap) return false;
            out[pos++] = (char)c;
        } else {
            if (pos + 3 >= cap) return false;
            pos += (size_t)snprintf(out + pos, cap - pos, "%%%02X", c);
        }
    }
    if (pos >= cap) return false;
    out[pos] = 0;
    return true;
}

static bool append_fmt(char *out, size_t *pos, size_t cap, const char *fmt, ...) {
    if (*pos >= cap) return false;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(out + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= cap - *pos) {
        out[*pos] = 0;
        return false;
    }
    *pos += (size_t)w;
    return true;
}

static bool html_append_esc(char *out, size_t *pos, size_t cap, const char *s) {
    size_t p = *pos;
    for (; *s; s++) {
        const char *rep = NULL;
        if (*s == '&')      rep = "&amp;";
        else if (*s == '<') rep = "&lt;";
        else if (*s == '>') rep = "&gt;";
        size_t n = rep ? strlen(rep) : 1;
        if (p + n >= cap) {
            out[p] = 0;
            return false;
        }
        if (rep) memcpy(out + p, rep, n);
        else     out[p] = *s;
        p += n;
    }
    out[p] = 0;
    *pos = p;
    return true;
}

/* One row per .txt/.dd file, with the same actions the old text fields had. */
static void list_scripts_html(const char *dir, bool stick, char *out, size_t out_size) {
    if (out_size == 0) return;
    out[0] = 0;
    DIR *d = opendir(dir);
    if (!d) {
        snprintf(out, out_size, "<li class=\"empty\">none</li>");
        return;
    }
    size_t pos = 0;
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d))) {
        if (e->d_type == DT_DIR) continue;
        const char *dot = strrchr(e->d_name, '.');
        if (!dot || (strcasecmp(dot, ".txt") && strcasecmp(dot, ".dd"))) continue;
        if (out_size - pos < 640) break;

        char enc[768];
        if (!url_encode_to(enc, sizeof(enc), e->d_name)) continue;

        size_t mark = pos;
        bool ok = append_fmt(out, &pos, out_size, "<li><span class=\"n\">");
        ok = ok && html_append_esc(out, &pos, out_size, e->d_name);
        ok = ok && append_fmt(out, &pos, out_size, "</span><span class=\"act\">");
        if (stick) {
            ok = ok && append_fmt(out, &pos, out_size,
                "<a href=\"/get?t=%s&amp;stickrun=%s\">Run</a>"
                "<a class=\"del\" href=\"/get?t=%s&amp;stickdel=%s\" "
                "onclick=\"return confirm('Delete this script from the stick?')\">Delete</a>",
                s_web_token, enc, s_web_token, enc);
        } else {
            ok = ok && append_fmt(out, &pos, out_size,
                "<a href=\"/get?t=%s&amp;filerun=%s\">Run</a>"
                "<a href=\"/get?t=%s&amp;copystick=%s\">Copy</a>"
                "<a class=\"del\" href=\"/get?t=%s&amp;filedel=%s\" "
                "onclick=\"return confirm('Delete this script from the SD card?')\">Delete</a>",
                s_web_token, enc, s_web_token, enc, s_web_token, enc);
        }
        ok = ok && append_fmt(out, &pos, out_size, "</span></li>");
        if (!ok) {
            out[mark] = 0;
            pos = mark;
            break;
        }
        n++;
    }
    closedir(d);
    if (n == 0) snprintf(out, out_size, "<li class=\"empty\">none</li>");
}

static void stick_space_html(char *out, size_t n) {
    if (!stick_ready()) { out[0] = 0; return; }
    uint64_t total = 0, freeb = 0;
    esp_vfs_fat_info(STICK_BASE, &total, &freeb);
    unsigned pct = 0;
    if (total > 0) {
        pct = (unsigned)(((total - freeb) * 100) / total);
        if (pct > 100) pct = 100;
    }
    snprintf(out, n,
             "<div class=\"space\"><span>%lluK free of %lluK</span>"
             "<div class=\"meter\"><i style=\"width:%u%%\"></i></div></div>",
             (unsigned long long)(freeb / 1024),
             (unsigned long long)(total / 1024), pct);
}

/* ── Web page ────────────────────────────────────────────────────────────── */

static char *build_main_page(void) {
    char space[192];
    char *sd_list = malloc(8192);
    char *stick_list = malloc(8192);
    if (!sd_list || !stick_list) {
        free(sd_list);
        free(stick_list);
        return NULL;
    }
    if (sd_card_is_mounted()) list_scripts_html(SD_BASE, false, sd_list, 8192);
    else snprintf(sd_list, 8192, "<li class=\"empty\">SD not mounted</li>");
    if (stick_ready()) list_scripts_html(STICK_BASE, true, stick_list, 8192);
    else snprintf(stick_list, 8192, "<li class=\"empty\">storage off</li>");
    stick_space_html(space, sizeof(space));

    size_t buf_size = 24576;
    char *page = malloc(buf_size);
    if (!page) {
        free(sd_list);
        free(stick_list);
        return NULL;
    }

    char tok[64];   /* goes into every form, see web_token_new() */
    snprintf(tok, sizeof(tok), "<input type=\"hidden\" name=\"t\" value=\"%s\">", s_web_token);

    int wrote = snprintf(page, buf_size,
        "<!DOCTYPE html><html lang=\"en\"><head>"
        "<meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Josho - Rubber Ducky</title><style>"
        ":root{--bg:#0e0a1f;--surface:#1a1236;--raised:#251a4a;--line:#382a66;"
        "--text:#e6e2ff;--muted:#8c86bd;--title:#7bebff;--accent:#ff29d6;"
        "--err:#ff4d6b}"
        "*{box-sizing:border-box}html,body{margin:0}"
        "body{background:var(--bg) linear-gradient(180deg,#1a0b3a 0,var(--bg) 320px) no-repeat;"
        "color:var(--text);min-height:100vh;"
        "font:15px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif}"
        "main{max-width:920px;margin:0 auto;padding:16px}"
        "header{display:flex;align-items:center;gap:12px;flex-wrap:wrap}"
        "h1{margin:0;font-size:30px;font-style:italic;letter-spacing:3px;"
        "background:linear-gradient(180deg,#fff 10%%,var(--title) 45%%,var(--accent) 95%%);"
        "-webkit-background-clip:text;background-clip:text;color:transparent}"
        ".badge{font-size:12px;padding:2px 8px;border-radius:10px;"
        "border:1px solid var(--line);color:var(--muted)}"
        ".rule{height:2px;margin:12px 0;border:0;"
        "background:linear-gradient(90deg,var(--accent),transparent)}"
        ".card{background:var(--surface);border-radius:8px;padding:12px 14px;margin-bottom:12px}"
        "h2{margin:0 0 8px;font-size:12px;font-weight:600;letter-spacing:.06em;"
        "text-transform:uppercase;color:var(--muted)}"
        "label{display:block;margin:12px 0 4px;font-size:12px;color:var(--muted)}"
        "label:first-of-type{margin-top:0}"
        "form{margin:0}"
        ".line{display:flex;flex-wrap:wrap;gap:8px;margin:0 0 8px}"
        ".line:last-child{margin-bottom:0}"
        "input[type=text],textarea{font:inherit;color:var(--text);background:var(--bg);"
        "border:1px solid var(--line);border-radius:6px;padding:7px 10px}"
        "input[type=text]{flex:1;min-width:140px}"
        "textarea{width:100%%;min-height:110px;resize:vertical;margin:0 0 8px}"
        "input:focus,textarea:focus{outline:none;border-color:var(--title)}"
        "button{font:inherit;color:var(--text);background:var(--raised);cursor:pointer;"
        "border:1px solid var(--line);border-radius:6px;padding:7px 12px}"
        "button:hover{border-color:var(--title)}"
        "button.primary{background:var(--accent);border-color:var(--accent);"
        "color:#14041a;font-weight:600}"
        "button.primary:hover{filter:brightness(1.15)}"
        "button.del:hover{border-color:var(--err);color:var(--err)}"
        "ul.files{list-style:none;margin:0 0 10px;padding:0}"
        "ul.files li{display:flex;align-items:center;gap:8px;padding:6px 2px;"
        "border-bottom:1px solid #241a45}"
        "ul.files li:last-child{border-bottom:0}"
        "ul.files .n{flex:1;min-width:0;word-break:break-all}"
        "ul.files .act{white-space:nowrap}"
        "ul.files .act a{display:inline-block;margin-left:4px;padding:3px 8px;"
        "font-size:13px;color:var(--text);background:var(--raised);"
        "text-decoration:none;border:1px solid var(--line);border-radius:6px}"
        "ul.files .act a:hover{border-color:var(--title)}"
        "ul.files .act a.del:hover{border-color:var(--err);color:var(--err)}"
        "li.empty{display:block;color:var(--muted)}"
        ".space{margin:0 0 8px;font-size:12px;color:var(--muted)}"
        ".meter{height:5px;margin-top:4px;background:var(--raised);"
        "border-radius:3px;overflow:hidden}"
        ".meter i{display:block;height:100%%;"
        "background:linear-gradient(90deg,var(--title),var(--accent))}"
        ".cols{display:flex;gap:12px;flex-wrap:wrap;align-items:flex-start}"
        ".cols>.card{flex:1;min-width:260px}"
        "</style></head><body><main>"
        "<header><h1>JOSHO</h1><span class=\"badge\">Rubber Ducky</span></header>"
        "<hr class=\"rule\">"
        "<section class=\"card\"><h2>Keyboard</h2>"
        "<label>Type string</label>"
        "<form class=\"line\" action=\"/get\">%s"
        "<input type=\"text\" name=\"input1\" placeholder=\"text to type\">"
        "<button class=\"primary\" type=\"submit\">Send</button></form>"
        "<label>DuckyScript command</label>"
        "<form class=\"line\" action=\"/get\">%s"
        "<input type=\"text\" name=\"input2\" placeholder=\"e.g. GUI r\">"
        "<button type=\"submit\">Run</button></form>"
        "<form class=\"line\" action=\"/get\">%s"
        "<input type=\"hidden\" name=\"button1\" value=\"1\">"
        "<button type=\"submit\">RickRoll</button></form>"
        "</section>"
        "<div class=\"cols\">"
        "<section class=\"card\"><h2>SD card</h2><ul class=\"files\">%s</ul>"
        "<form action=\"/get\">%s<textarea name=\"code\" rows=\"5\" "
        "placeholder=\"DELAY 500&#10;GUI r&#10;PRINTLN notepad\"></textarea>"
        "<div class=\"line\"><input type=\"text\" name=\"filesave\" placeholder=\"/script.txt\">"
        "<button class=\"primary\" type=\"submit\">Save to SD</button></div></form>"
        "</section>"
        "<section class=\"card\"><h2>Stick storage</h2>%s<ul class=\"files\">%s</ul>"
        "<form action=\"/get\">%s<textarea name=\"code\" rows=\"5\" "
        "placeholder=\"DELAY 500&#10;GUI r&#10;PRINTLN notepad\"></textarea>"
        "<div class=\"line\"><input type=\"text\" name=\"sticksave\" placeholder=\"payload.txt\">"
        "<button class=\"primary\" type=\"submit\">Save to stick</button></div></form>"
        "</section>"
        "</div></main></body></html>",
        tok, tok, tok, sd_list, tok, space, stick_list, tok
    );
    free(sd_list);
    free(stick_list);
    if (wrote < 0 || (size_t)wrote >= buf_size) {
        free(page);
        return NULL;
    }
    return page;
}

/* ── HTTP handlers ───────────────────────────────────────────────────────── */

static void send_page(httpd_req_t *req) {
    char *page = build_main_page();
    if (!page) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return; }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
    free(page);
}

static esp_err_t root_get_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;
    send_page(req);
    return ESP_OK;
}

static void save_to(rd_src_t src, const char *name, const char *content) {
    char path[320];
    make_abs(path, sizeof(path), src, name);
    FILE *f = fopen(path, "w");
    if (!f) { RD_LOGW("Cannot create %s", path); return; }
    fputs(content, f);
    fclose(f);
    RD_LOGI("Saved %s", path);
}

static void delete_in(rd_src_t src, const char *name) {
    char path[320];
    make_abs(path, sizeof(path), src, name);
    if (remove(path) == 0) RD_LOGI("Deleted %s", path);
}

static esp_err_t get_handler(httpd_req_t *req) {
    if (!check_auth(req)) return ESP_OK;

    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) { send_page(req); return ESP_OK; }

    char *qs = malloc(qlen + 1);
    if (!qs) { httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM"); return ESP_OK; }
    httpd_req_get_url_query_str(req, qs, qlen + 1);

    char val[512] = {0};
    char val2[512] = {0};

    if (!query_get(qs, "t", val, sizeof(val)) || !web_token_ok(val)) {
        free(qs);
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_sendstr(req, "This link is not valid any more. <a href=\"/\">Open the page again</a>.");
        return ESP_OK;
    }

    if (query_get(qs, "input1", val, sizeof(val))) {
        enqueue_job(JOB_TYPE, val);
    } else if (query_get(qs, "input2", val, sizeof(val))) {
        enqueue_job(JOB_SCRIPT, val);
    } else if (query_get(qs, "code", val, sizeof(val)) &&
               query_get(qs, "filesave", val2, sizeof(val2))) {
        save_to(RD_SRC_SD, val2, val);
    } else if (query_get(qs, "code", val, sizeof(val)) &&
               query_get(qs, "sticksave", val2, sizeof(val2))) {
        save_to(RD_SRC_STICK, val2, val);
    } else if (query_get(qs, "button1", val, sizeof(val))) {
        enqueue_job(JOB_RICK, NULL);
    } else if (query_get(qs, "filerun", val, sizeof(val))) {
        char path[320]; make_abs(path, sizeof(path), RD_SRC_SD, val); enqueue_job(JOB_FILE, path);
    } else if (query_get(qs, "stickrun", val, sizeof(val))) {
        char path[320]; make_abs(path, sizeof(path), RD_SRC_STICK, val); enqueue_job(JOB_FILE, path);
    } else if (query_get(qs, "copystick", val, sizeof(val))) {
        copy_sd_to_stick(val);
    } else if (query_get(qs, "filedel", val, sizeof(val))) {
        delete_in(RD_SRC_SD, val);
    } else if (query_get(qs, "stickdel", val, sizeof(val))) {
        delete_in(RD_SRC_STICK, val);
    }

    free(qs);
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t start_http_server(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size   = 12288;

    web_token_new();
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) return ret;

    static const httpd_uri_t root_uri = { .uri = "/", .method = HTTP_GET, .handler = root_get_handler };
    httpd_register_uri_handler(s_server, &root_uri);
    static const httpd_uri_t get_uri = { .uri = "/get", .method = HTTP_GET, .handler = get_handler };
    httpd_register_uri_handler(s_server, &get_uri);
    return ESP_OK;
}

static void stop_http_server(void) {
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}

/* ── USB HID init ────────────────────────────────────────────────────────── */

/*
 * esp_tinyusb's default configuration descriptor only describes MSC, CDC
 * and NCM. With MSC enabled in Kconfig, that default is what the host
 * gets: a disk, and no keyboard interface. Reports then go nowhere,
 * because tud_hid_ready() stays false. This descriptor is a boot keyboard
 * only. The product id is the HID-only value, not the MSC+HID id the
 * other USB modes use, so the PC does not reuse a cached disk driver.
 */
static const uint8_t s_hid_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD()
};

#define RD_HID_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN)

static const uint8_t s_hid_cfg_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, RD_HID_CFG_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_KEYBOARD,
                       sizeof(s_hid_report_desc), 0x81, 8, 10),
};
_Static_assert(sizeof(s_hid_cfg_desc) == RD_HID_CFG_LEN, "HID config descriptor length");

static const tusb_desc_device_t s_hid_dev_desc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = TINYUSB_ESPRESSIF_VID,
    .idProduct          = 0x4004,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static esp_err_t hid_keyboard_init(void) {
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    tusb_cfg.descriptor.device = &s_hid_dev_desc;
    tusb_cfg.descriptor.full_speed_config = s_hid_cfg_desc;
    esp_err_t err = tinyusb_driver_install(&tusb_cfg);
    s_hid_up = (err == ESP_OK);
    return err;
}

/* ── Screens ─────────────────────────────────────────────────────────────── */

#define LIST_TOP   16
#define LIST_ROW_H 9
#define LIST_ROWS  5

static void draw_list_row(int row, const char *label, bool sel) {
    const uint16_t y = LIST_TOP + row * LIST_ROW_H;
    const uint16_t bg = sel ? THEME_SELECT : THEME_BG;
    const uint16_t fg = sel ? THEME_TEXT : THEME_MUTED;
    tft_fill_rect(0, y, TFT_WIDTH, LIST_ROW_H, bg);
    if (sel) tft_fill_rect(0, y, 2, LIST_ROW_H, THEME_ACCENT);
    tft_display_set_text_color(fg, bg);
    tft_display_set_cursor(6, y);
    tft_display_print(label, fg);
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
}

/* One display line holds 26 characters; longer text ends in "..". */
#define LINE_CHARS 26

static const char *fit_line(char out[LINE_CHARS + 1], const char *text) {
    if (strlen(text) <= LINE_CHARS) return text;
    memcpy(out, text, LINE_CHARS - 2);
    strcpy(out + LINE_CHARS - 2, "..");
    return out;
}

static void draw_home(void) {
    tft_ui_title("Rubber Ducky");
    for (int i = 0; i < HOME_COUNT; i++)
        draw_list_row(i, s_home_labels[i], i == s_home_sel);
    char note[80], fit[LINE_CHARS + 1];
    if (s_mode == RD_MODE_WIFI)
        snprintf(note, sizeof(note), "On start: WiFi Ducky");
    else if (s_mode == RD_MODE_RUN)
        snprintf(note, sizeof(note), "On start: %s", s_path);
    else
        snprintf(note, sizeof(note), "On start: nothing");
    tft_ui_hint(fit_line(fit, note));
}

static void draw_script(void) {
    char fit[LINE_CHARS + 1];
    tft_ui_title(fit_line(fit, s_pick[s_pick_sel]));
    for (int i = 0; i < SCRIPT_COUNT; i++)
        draw_list_row(i, s_script_labels[i], i == s_script_sel);
    tft_ui_hint("Click=next  Hold=select");
}

static void draw_pick(void) {
    tft_ui_title(s_pick_stick ? "Run from stick" : "Run from SD");
    int base = 0;
    if (s_pick_count == 0) {
        /* No files: a muted note on row 0, the "Back" entry below it */
        draw_list_row(0, "(no .txt / .dd files)", false);
        base = 1;
    }
    int total = s_pick_count + 1;   /* entries + "Back" */
    if (s_pick_sel < s_pick_off) s_pick_off = s_pick_sel;
    if (s_pick_sel >= s_pick_off + LIST_ROWS) s_pick_off = s_pick_sel - LIST_ROWS + 1;
    for (int row = 0; row < LIST_ROWS && (s_pick_off + row) < total; row++) {
        int idx = s_pick_off + row;
        const char *label = (idx == s_pick_count) ? "< Back" : s_pick[idx];
        draw_list_row(base + row, label, idx == s_pick_sel);
    }
    tft_ui_hint("Click=next  Hold=select");
}

static void start_wifi(void) {
    wifi_mgr_display_connecting();
    esp_err_t ret = wifi_mgr_start(WIFI_MGR_PREFER_STA);
    if (ret != ESP_OK) {
        tft_ui_title("Rubber Ducky");
        tft_display_println("WiFi start failed!", THEME_ERR);
        tft_ui_action("Back");
        s_screen = RD_RESULT;
        return;
    }
    if (!s_server && start_http_server() != ESP_OK)
        RD_LOGE("HTTP server failed");

    tft_ui_title("Rubber Ducky");
    wifi_mgr_display_info(NULL);
    {
        char st[24], sd_msg[32];
        snprintf(sd_msg, sizeof(sd_msg), "SD: %s", sd_card_status_text(st, sizeof(st)));
        tft_display_println(sd_msg, sd_card_is_mounted() ? THEME_OK : THEME_WARN);
    }
    wifi_mgr_display_login();
    tft_ui_action("Back");
    s_screen = RD_WIFI;
}

static void stop_wifi(void) {
    stop_http_server();
    wifi_mgr_stop();
}

static void go_home(void) {
    s_home_sel = 0;
    s_screen = RD_HOME;
    draw_home();
}

/* Runs in the worker for JOB_UI_RUN / JOB_UI_AUTOSTART: optional
 * countdown, the script, then the result screen. A button press sets
 * s_cancel and ends either part. */
static void run_from_button(const char *abs, bool countdown) {
    char fit[LINE_CHARS + 1], line[32];

    if (countdown) {
        /* Also gives the host time to enumerate the HID keyboard */
        tft_ui_title("Rubber Ducky");
        tft_display_println("Autostart:", THEME_WARN);
        tft_display_println(fit_line(fit, s_run_name), THEME_INFO);
        tft_ui_action("Press to cancel");
        for (int left = AUTOSTART_COUNTDOWN_S; left > 0 && !stop_requested(); left--) {
            snprintf(line, sizeof(line), "Types in %d s ", left);
            tft_display_set_text_color(THEME_TEXT, THEME_BG);
            tft_display_set_cursor(4, 14 + 3 * tft_display_line_height());
            tft_display_print(line, THEME_TEXT);
            delay_ms(1000);
        }
        if (s_abort) return;
        if (s_cancel) {
            tft_display_keep_awake(false);
            go_home();
            return;
        }
    }

    tft_ui_title("Rubber Ducky");
    tft_display_println("Running:", THEME_WARN);
    tft_display_println(fit_line(fit, s_run_name), THEME_INFO);
    tft_ui_action("Press to stop");

    bool ok = run_script_abs(abs);
    if (s_abort) return;
    const bool stopped = s_cancel;
    if (stopped && tud_hid_ready())
        tud_hid_keyboard_report(0, 0, NULL);   /* no key may stay pressed on the host */

    tft_ui_title("Rubber Ducky");
    tft_display_println(stopped ? "Stopped:" : ok ? "Done:" : "Not found:",
                        stopped ? THEME_WARN : ok ? THEME_OK : THEME_ERR);
    tft_display_println(fit_line(fit, s_run_name), THEME_INFO);
    if (!ok && !stopped) {
        tft_display_println("", THEME_TEXT);
        tft_display_println(s_run_src == RD_SRC_STICK ? "Not on stick" : "Not on SD card", THEME_WARN);
    }
    tft_ui_action("Back");
    tft_display_keep_awake(false);
    s_screen = RD_RESULT;
}

/* Queue a script for the worker; called from the button task. */
static void start_run(rd_src_t src, const char *name, bool countdown) {
    char path[320];
    make_abs(path, sizeof(path), src, name);
    s_run_src = src;
    snprintf(s_run_name, sizeof(s_run_name), "%s", name);
    s_cancel = false;
    s_screen = RD_BUSY;
    tft_display_keep_awake(true);   /* "Stop" must stay reachable with one press */
    if (!enqueue_job(countdown ? JOB_UI_AUTOSTART : JOB_UI_RUN, path)) {
        tft_display_keep_awake(false);
        tft_ui_title("Rubber Ducky");
        tft_display_println("Could not start", THEME_ERR);
        tft_ui_action("Back");
        s_screen = RD_RESULT;
    }
}

/* ── Button handlers (run in the button task) ────────────────────────────── */

static void pick_open(bool stick) {
    if (stick && !stick_ready()) {
        draw_home();
        tft_ui_hint("Stick storage off");
        return;
    }
    if (!stick && !sd_card_is_mounted()) {
        draw_home();
        tft_ui_hint("No SD card");
        return;
    }
    pick_fill(stick);
    s_screen = RD_PICK;
    draw_pick();
}

static void home_activate(int sel) {
    switch (sel) {
    case HOME_WIFI:
        s_mode = RD_MODE_WIFI;
        settings_save();
        start_wifi();
        break;
    case HOME_RUN_SD:
        pick_open(false);
        break;
    case HOME_RUN_STICK:
        pick_open(true);
        break;
    case HOME_STANDBY:
        s_mode = RD_MODE_OFF;
        settings_save();
        draw_home();
        break;
    case HOME_EXIT:
        app_input_request_exit();
        break;
    }
}

static void pick_activate(void) {
    if (s_pick_sel == s_pick_count) {   /* Back */
        go_home();
        return;
    }
    if (s_pick_sel < s_pick_count) {
        s_script_sel = 0;
        s_screen = RD_SCRIPT;
        draw_script();
    }
}

static void script_activate(void) {
    const rd_src_t src = s_pick_stick ? RD_SRC_STICK : RD_SRC_SD;
    switch (s_script_sel) {
    case SCRIPT_RUN:            /* once; the start action stays as it is */
        start_run(src, s_pick[s_pick_sel], false);
        break;
    case SCRIPT_ON_START:       /* only saved here; the home screen shows it */
        s_src = src;
        strncpy(s_path, s_pick[s_pick_sel], RD_NAME_MAX);
        s_path[RD_NAME_MAX] = 0;
        s_mode = RD_MODE_RUN;
        settings_save();
        go_home();
        break;
    default:
        s_screen = RD_PICK;
        draw_pick();
        break;
    }
}

/* Button down: stops a countdown or a running script at once. */
static void rd_on_press(void) {
    s_swallow_press = false;
    if (s_screen == RD_BUSY) {
        s_cancel = true;        /* the worker shows what happened */
        s_swallow_press = true;
    }
}

static void rd_on_click(void) {
    if (s_swallow_press) { s_swallow_press = false; return; }
    switch (s_screen) {
    case RD_HOME:
        s_home_sel = (s_home_sel + 1) % HOME_COUNT;
        draw_home();
        break;
    case RD_PICK:
        s_pick_sel = (s_pick_sel + 1) % (s_pick_count + 1);
        draw_pick();
        break;
    case RD_SCRIPT:
        s_script_sel = (s_script_sel + 1) % SCRIPT_COUNT;
        draw_script();
        break;
    default:
        break;  /* WiFi / result: a click does nothing; busy: see rd_on_press */
    }
}

static void rd_on_hold(void) {
    if (s_swallow_press) { s_swallow_press = false; return; }
    switch (s_screen) {
    case RD_HOME:
        home_activate(s_home_sel);
        break;
    case RD_PICK:
        pick_activate();
        break;
    case RD_SCRIPT:
        script_activate();
        break;
    case RD_BUSY:
        break;
    case RD_WIFI:
        stop_wifi();
        go_home();
        break;
    case RD_RESULT:
        go_home();
        break;
    }
}

/* ── Public API ──────────────────────────────────────────────────────────── */

esp_err_t rubber_ducky_init(void) {
    if (s_running) return ESP_OK;

    ESP_LOGI(TAG, "Initialising Rubber Ducky...");
    tft_ui_title("Rubber Ducky");
    tft_display_println("Initializing...", THEME_OK);

    if (hid_keyboard_init() != ESP_OK)
        tft_display_println("HID init failed", THEME_ERR);

    stick_mount();                 /* internal storage (formats on first use) */

    sd_card_init();

    settings_load();
    app_input_set(rd_on_click, rd_on_hold);
    app_input_set_press(rd_on_press);
    s_swallow_press = false;
    worker_start();
    s_running = true;

    /* Perform the saved start action */
    if (s_mode == RD_MODE_WIFI) {
        start_wifi();
    } else if (s_mode == RD_MODE_RUN && s_path[0]) {
        /* Counts down first: time to cancel with the button */
        start_run(s_src, s_path, true);
    } else {
        go_home();
    }
    return ESP_OK;
}

void rubber_ducky_deinit(void) {
    if (!s_running) return;

    stop_http_server();
    wifi_mgr_stop();
    worker_stop();
    if (s_hid_up) {
        tinyusb_driver_uninstall();
        s_hid_up = false;
    }
    stick_unmount();
    sd_card_deinit();
    app_input_clear();
    tft_display_keep_awake(false);
    s_running = false;

    tft_ui_title("Rubber Ducky stopped");
    vTaskDelay(pdMS_TO_TICKS(600));
}

bool rubber_ducky_is_running(void) {
    return s_running;
}

/* ── TinyUSB HID callbacks (required by the stack) ───────────────────────── */

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance) {
    (void)instance;
    return s_hid_report_desc;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                                hid_report_type_t report_type,
                                uint8_t *buffer, uint16_t reqlen) {
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                            hid_report_type_t report_type,
                            const uint8_t *buffer, uint16_t bufsize) {
    (void)instance; (void)report_id; (void)report_type; (void)buffer; (void)bufsize;
}
