/*
 * "Update": firmware update from the project's GitHub releases.
 *
 * A release carries josho-update.bin (the app image) and
 * josho-update.bin.sig (64 bytes, ECDSA P-256 over the SHA-256 of that
 * file, made with tools/sign_update.py). The stick
 *   1. reads the version in the header of the latest image and offers it
 *      only if it is newer than the running one,
 *   2. downloads the signature and the image into the free app partition,
 *   3. hashes what is now in flash and checks the signature against
 *      OTA_PUBKEY; only then the new partition becomes the boot partition.
 * HTTPS protects the transport; the signature protects against a release
 * that was not made by the key's owner.
 */
#include "ota_update.h"
#include "ota_pubkey.h"
#include "tft_display.h"
#include "wifi_manager.h"
#include "app_input.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "psa/crypto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "Update";

/* A fork that makes its own releases changes this and the key. */
#define RELEASE_URL "https://github.com/timheide/josho/releases/latest/download/"
#define IMAGE_URL   RELEASE_URL "josho-update.bin"
#define SIG_URL     IMAGE_URL ".sig"
#define SIG_LEN     64

typedef enum {
    ST_BUSY,        /* connecting, checking, installing: the button does nothing */
    ST_OFFER,       /* a newer version is there: Back / Install */
    ST_NOTE,        /* a result is on screen: Back */
} state_t;

static volatile bool s_running;
static volatile state_t s_state;
static volatile bool s_install;         /* choice on the offer screen */
static volatile TaskHandle_t s_task;
static char s_new_version[32];

/* ---- versions ----------------------------------------------------------- */

const char *ota_update_version(void)
{
    return esp_app_get_description()->version;
}

/* "1.2", "v1.2.3" -> numbers; false for anything else (e.g. a git hash) */
static bool parse_version(const char *s, int v[3])
{
    v[0] = v[1] = v[2] = 0;
    if (*s == 'v')
        s++;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 2;
}

static bool is_newer(const char *candidate)
{
    int a[3], b[3];
    if (!parse_version(candidate, a) || !parse_version(ota_update_version(), b))
        return false;
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i])
            return a[i] > b[i];
    return false;
}

/* ---- screens ------------------------------------------------------------ */

static void draw_base(void)
{
    char line[40];
    tft_ui_title("Update");
    snprintf(line, sizeof(line), "Installed: %s", ota_update_version());
    tft_display_println(line, THEME_TEXT);
}

static void show_busy(const char *text)
{
    s_state = ST_BUSY;
    draw_base();
    tft_display_println(text, THEME_WARN);
}

/* A result; the bottom row offers the way back. */
static void show_note(uint16_t color, const char *line1, const char *line2)
{
    draw_base();
    tft_display_println(line1, color);
    if (line2)
        tft_display_println(line2, THEME_TEXT);
    tft_ui_action("Back");
    s_state = ST_NOTE;
}

static void draw_offer_choice(void)
{
    tft_ui_action(s_install ? "Install" : "Back");
}

static void show_offer(void)
{
    char line[48];
    draw_base();
    snprintf(line, sizeof(line), "New: %s", s_new_version);
    tft_display_println(line, THEME_OK);
    tft_display_println("", THEME_TEXT);
    tft_display_println("Click: Back / Install", THEME_HINT);
    s_install = false;          /* "Back" is selected first */
    draw_offer_choice();
    s_state = ST_OFFER;
}

#define BAR_X 4
#define BAR_Y 46
#define BAR_W (TFT_WIDTH - 2 * BAR_X)
#define BAR_H 5

static void draw_progress(int percent)
{
    const uint16_t w = (uint16_t)(BAR_W * percent / 100);
    tft_fill_rect(BAR_X, BAR_Y, w, BAR_H, THEME_TITLE);
    tft_fill_rect(BAR_X + w, BAR_Y, BAR_W - w, BAR_H, THEME_SURFACE);
}

/* ---- network ------------------------------------------------------------ */

/* GitHub answers with a redirect to a long signed address: the default
 * 512-byte buffers are too small for it. */
static void http_config(esp_http_client_config_t *c, const char *url)
{
    memset(c, 0, sizeof(*c));
    c->url = url;
    c->crt_bundle_attach = esp_crt_bundle_attach;
    c->timeout_ms = 15000;
    c->buffer_size = 4096;
    c->buffer_size_tx = 4096;
    c->keep_alive_enable = true;
}

static esp_err_t ota_begin(esp_https_ota_handle_t *h)
{
    esp_http_client_config_t http;
    http_config(&http, IMAGE_URL);
    esp_https_ota_config_t cfg = { .http_config = &http };
    return esp_https_ota_begin(&cfg, h);
}

/* Version of the latest release, from the header of its image. */
static esp_err_t latest_version(char *out, size_t len)
{
    esp_https_ota_handle_t h = NULL;
    esp_err_t e = ota_begin(&h);
    if (e != ESP_OK)
        return e;
    esp_app_desc_t desc;
    e = esp_https_ota_get_img_desc(h, &desc);
    if (e == ESP_OK)
        snprintf(out, len, "%s", desc.version);
    esp_https_ota_abort(h);
    return e;
}

typedef struct {
    uint8_t data[SIG_LEN + 1];  /* one more, to notice a file that is too long */
    size_t len;
} sig_buf_t;

static esp_err_t on_sig_data(esp_http_client_event_t *evt)
{
    sig_buf_t *b = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA &&
        esp_http_client_get_status_code(evt->client) == 200) {
        size_t n = evt->data_len;
        if (n > sizeof(b->data) - b->len)
            n = sizeof(b->data) - b->len;
        memcpy(b->data + b->len, evt->data, n);
        b->len += n;
    }
    return ESP_OK;
}

static bool fetch_signature(uint8_t sig[SIG_LEN])
{
    sig_buf_t buf = { .len = 0 };
    esp_http_client_config_t http;
    http_config(&http, SIG_URL);
    http.event_handler = on_sig_data;
    http.user_data = &buf;
    esp_http_client_handle_t c = esp_http_client_init(&http);
    if (!c)
        return false;
    const esp_err_t e = esp_http_client_perform(c);
    const int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    if (e != ESP_OK || status != 200 || buf.len != SIG_LEN) {
        ESP_LOGW(TAG, "signature: %s, HTTP %d, %u bytes", esp_err_to_name(e), status, (unsigned)buf.len);
        return false;
    }
    memcpy(sig, buf.data, SIG_LEN);
    return true;
}

/* ---- signature ---------------------------------------------------------- */

/* Hashes the first len bytes of the partition (what was just written) and
 * checks the signature over that hash with the built-in public key. */
static bool signature_ok(const esp_partition_t *part, size_t len, const uint8_t sig[SIG_LEN])
{
    if (!part || len == 0 || len > part->size || psa_crypto_init() != PSA_SUCCESS)
        return false;

    uint8_t hash[32];
    size_t hash_len = 0;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    uint8_t *chunk = malloc(4096);
    bool ok = chunk && psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS;
    for (size_t off = 0; ok && off < len; ) {
        const size_t n = len - off < 4096 ? len - off : 4096;
        ok = esp_partition_read(part, off, chunk, n) == ESP_OK &&
             psa_hash_update(&op, chunk, n) == PSA_SUCCESS;
        off += n;
    }
    free(chunk);
    ok = ok && psa_hash_finish(&op, hash, sizeof(hash), &hash_len) == PSA_SUCCESS;
    if (!ok) {
        psa_hash_abort(&op);
        return false;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_key_id_t key = 0;
    if (psa_import_key(&attr, OTA_PUBKEY, sizeof(OTA_PUBKEY), &key) != PSA_SUCCESS)
        return false;
    const psa_status_t st = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                                            hash, hash_len, sig, SIG_LEN);
    psa_destroy_key(key);
    return st == PSA_SUCCESS;
}

/* ---- the two steps ------------------------------------------------------ */

static void check(void)
{
    if (!wifi_mgr_has_credentials()) {
        show_note(THEME_WARN, "No WiFi saved.", "Use \"WiFi Setup\" first.");
        return;
    }
    show_busy("Connecting...");
    if (wifi_mgr_start(WIFI_MGR_REQUIRE_STA) != ESP_OK) {
        wifi_mgr_status_t st;
        wifi_mgr_get_status(&st);
        show_note(THEME_ERR, "No WiFi connection",
                  st.last_error ? wifi_mgr_error_text(st.last_error) : NULL);
        return;
    }
    show_busy("Checking...");
    const esp_err_t e = latest_version(s_new_version, sizeof(s_new_version));
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "check failed: %s", esp_err_to_name(e));
        show_note(THEME_ERR, "Check failed", "No internet?");
    } else if (is_newer(s_new_version)) {
        show_offer();
    } else {
        ESP_LOGI(TAG, "latest release is %s", s_new_version);
        show_note(THEME_OK, "Up to date", NULL);
    }
}

static void install(void)
{
    char line[48];
    s_state = ST_BUSY;
    draw_base();
    snprintf(line, sizeof(line), "Installing: %s", s_new_version);
    tft_display_println(line, THEME_WARN);
    tft_display_println("Do not unplug.", THEME_TEXT);
    draw_progress(0);
    tft_display_keep_awake(true);

    const char *why = "Download failed";
    uint8_t sig[SIG_LEN];
    esp_https_ota_handle_t h = NULL;
    esp_app_desc_t desc;
    bool done = false;

    if (!fetch_signature(sig)) {
        why = "Release is not signed";
    } else if (ota_begin(&h) != ESP_OK) {
        h = NULL;
    } else if (esp_https_ota_get_img_desc(h, &desc) != ESP_OK || !is_newer(desc.version)) {
        why = "Not a newer version";    /* the release changed since the check */
    } else {
        /* the partition esp_https_ota writes to */
        const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
        const int total = esp_https_ota_get_image_size(h);
        esp_err_t e;
        int shown = -1;
        while ((e = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            const int percent = total > 0
                ? (int)(100LL * esp_https_ota_get_image_len_read(h) / total) : 0;
            if (percent != shown)
                draw_progress(shown = percent > 100 ? 100 : percent);
        }
        const int len = esp_https_ota_get_image_len_read(h);
        if (e != ESP_OK || !esp_https_ota_is_complete_data_received(h)) {
            ESP_LOGW(TAG, "download: %s", esp_err_to_name(e));
        } else if (!signature_ok(part, (size_t)len, sig)) {
            why = "Wrong signature";
        } else if ((e = esp_https_ota_finish(h)) != ESP_OK) {
            h = NULL;                   /* finish frees the handle, also on error */
            ESP_LOGW(TAG, "finish: %s", esp_err_to_name(e));
            why = "Firmware is damaged";
        } else {
            h = NULL;
            done = true;
        }
    }
    if (h)
        esp_https_ota_abort(h);
    tft_display_keep_awake(false);

    if (!done) {
        ESP_LOGW(TAG, "update refused: %s", why);
        show_note(THEME_ERR, "Not installed:", why);
        return;
    }
    ESP_LOGI(TAG, "installed %s, restarting", s_new_version);
    draw_base();
    tft_display_println("Installed.", THEME_OK);
    tft_display_println("Restarting...", THEME_TEXT);
    vTaskDelay(pdMS_TO_TICKS(1500));
    wifi_mgr_stop();
    esp_restart();
}

/* Network and flash work, away from the button task. */
static void worker(void *arg)
{
    (void)arg;
    check();
    while (s_running) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)) && s_running)
            install();
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ---- button ------------------------------------------------------------- */

static void on_click(void)
{
    if (s_state == ST_OFFER) {
        s_install = !s_install;
        draw_offer_choice();
    }
}

static void on_hold(void)
{
    if (s_state == ST_BUSY)
        return;
    if (s_state == ST_OFFER && s_install) {
        s_state = ST_BUSY;
        xTaskNotifyGive(s_task);
    } else {
        app_input_request_exit();
    }
}

/* ---- start / stop ------------------------------------------------------- */

void ota_update_start(void)
{
    if (s_running)
        return;
    s_running = true;
    s_state = ST_BUSY;
    draw_base();
    app_input_set(on_click, on_hold);
    TaskHandle_t task = NULL;
    if (xTaskCreate(worker, "update", 8192, NULL, 5, &task) == pdPASS) {
        s_task = task;
    } else {
        s_running = false;
        show_note(THEME_ERR, "Failed to start!", NULL);
    }
}

void ota_update_stop(void)
{
    if (!s_running)
        return;
    s_running = false;          /* the button is only free while the worker waits */
    for (int i = 0; i < 300 && s_task; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    wifi_mgr_stop();
}

void ota_update_confirm_running(void)
{
    esp_ota_mark_app_valid_cancel_rollback();
}
