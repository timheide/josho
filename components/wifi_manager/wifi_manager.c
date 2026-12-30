/*
 * wifi_manager: the only place that starts/stops esp_wifi.
 * See include/wifi_manager.h for the policy.
 */
#include "wifi_mgr_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "bootloader_random.h"
#include "nvs.h"
#include "mdns.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "tft_display.h"

static const char *TAG = "wifi_mgr";

#define NVS_NS          "wifi_mgr"
#define KEY_SSID        "ssid"
#define KEY_PASS        "pass"
#define KEY_AP_PASS     "ap_pass"
#define KEY_MIGRATED    "migrated"

#define BIT_GOT_IP      BIT0
#define BIT_FAIL        BIT1

#define AUTH_FAILS_MAX  3

/* ---- state ------------------------------------------------------------- */

static bool s_base_init;
static bool s_running;
static esp_netif_t *s_sta;
static esp_netif_t *s_ap;
static EventGroupHandle_t s_ev;
static esp_event_handler_instance_t s_h_wifi, s_h_ip;
static TimerHandle_t s_retry_timer;

static volatile bool s_want_sta;      /* (re)connect the STA interface */
static volatile bool s_connecting;    /* first connection attempt in progress */
static volatile bool s_sta_up;
static volatile bool s_assoc_seen;
static volatile int  s_auth_fails;
static volatile int  s_retry_n;
static bool s_hotspot;
static bool s_mdns;
static esp_ip4_addr_t s_sta_ip;
static wifi_mgr_error_t s_last_error;

static char s_ssid[33];
static char s_pass[65];
static char s_ap_ssid[33];
static char s_ap_pass[WIFI_MGR_AP_PASS_LEN + 1];

/* ---- NVS --------------------------------------------------------------- */

static bool nvs_get(const char *ns, const char *key, char *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK)
        return false;
    size_t l = len;
    esp_err_t e = nvs_get_str(h, key, out, &l);
    nvs_close(h);
    return e == ESP_OK;
}

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK)
        return e;
    e = nvs_set_str(h, KEY_SSID, ssid);
    if (e == ESP_OK)
        e = nvs_set_str(h, KEY_PASS, pass);
    if (e == ESP_OK)
        e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static bool load_credentials(char ssid[33], char pass[65])
{
    ssid[0] = pass[0] = '\0';
    if (!nvs_get(NVS_NS, KEY_SSID, ssid, 33) || !ssid[0])
        return false;
    nvs_get(NVS_NS, KEY_PASS, pass, 65); /* open networks have no password */
    return true;
}

static void erase_keys(const char *ns, const char *const *keys, int n)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READWRITE, &h) != ESP_OK)
        return;
    for (int i = 0; i < n; i++)
        nvs_erase_key(h, keys[i]);
    nvs_commit(h);
    nvs_close(h);
}

static const char *const s_legacy_portal[] = { "ssid", "password" };
static const char *const s_legacy_repeater[] = { "sta_ssid", "sta_pass", "ap_ssid", "ap_pass" };

/* Take over a network saved by the old captive portal or the repeater. */
static void migrate_legacy(void)
{
    char flag[4];
    if (nvs_get(NVS_NS, KEY_MIGRATED, flag, sizeof(flag)))
        return;

    char ssid[33], pass[65];
    if (!load_credentials(ssid, pass)) {
        if (nvs_get("wifi_config", "ssid", ssid, sizeof(ssid)) && ssid[0]) {
            pass[0] = '\0';
            nvs_get("wifi_config", "password", pass, sizeof(pass));
            save_credentials(ssid, pass);
            ESP_LOGI(TAG, "Took over saved network '%s' (captive portal)", ssid);
        } else if (nvs_get("wifi_repeater", "sta_ssid", ssid, sizeof(ssid)) && ssid[0]) {
            pass[0] = '\0';
            nvs_get("wifi_repeater", "sta_pass", pass, sizeof(pass));
            save_credentials(ssid, pass);
            ESP_LOGI(TAG, "Took over saved network '%s' (repeater)", ssid);
        }
    }
    erase_keys("wifi_config", s_legacy_portal, 2);
    erase_keys("wifi_repeater", s_legacy_repeater, 4);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, KEY_MIGRATED, "1");
        nvs_commit(h);
        nvs_close(h);
    }
}

bool wifi_mgr_has_credentials(void)
{
    char ssid[33], pass[65];
    return load_credentials(ssid, pass);
}

esp_err_t wifi_mgr_get_saved_ssid(char *ssid, size_t len)
{
    char s[33], p[65];
    if (!load_credentials(s, p))
        return ESP_ERR_NOT_FOUND;
    snprintf(ssid, len, "%s", s);
    return ESP_OK;
}

esp_err_t wifi_mgr_clear_credentials(void)
{
    static const char *const keys[] = { KEY_SSID, KEY_PASS };
    erase_keys(NVS_NS, keys, 2);
    erase_keys("wifi_config", s_legacy_portal, 2);
    erase_keys("wifi_repeater", s_legacy_repeater, 4);
    return wifi_mgr_has_credentials() ? ESP_FAIL : ESP_OK;
}

/* ---- hotspot credentials ----------------------------------------------- */

static void hotspot_init(void)
{
    if (s_ap_ssid[0])
        return;
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "Josho-%02X%02X", mac[4], mac[5]);

    /* 8 is the WPA2 minimum and the length older versions created */
    if (nvs_get(NVS_NS, KEY_AP_PASS, s_ap_pass, sizeof(s_ap_pass)) && strlen(s_ap_pass) >= 8)
        return;

    /* With RF off the RNG needs an entropy source: use SAR ADC noise. */
    const bool rf_on = s_running;
    if (!rf_on)
        bootloader_random_enable();
    /* 32 characters (no bias from the modulo), without the look-alikes l/1, o/0 */
    static const char alphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";
    for (int i = 0; i < WIFI_MGR_AP_PASS_LEN; i++)
        s_ap_pass[i] = alphabet[esp_random() % 32];
    if (!rf_on)
        bootloader_random_disable();
    s_ap_pass[WIFI_MGR_AP_PASS_LEN] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, KEY_AP_PASS, s_ap_pass);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Created hotspot password for %s", s_ap_ssid);
}

esp_err_t wifi_mgr_new_hotspot_password(void)
{
    if (s_running)
        return ESP_ERR_INVALID_STATE;
    static const char *const keys[] = { KEY_AP_PASS };
    erase_keys(NVS_NS, keys, 1);
    s_ap_ssid[0] = '\0';          /* makes hotspot_init() create and save a new one */
    memset(s_ap_pass, 0, sizeof(s_ap_pass));
    hotspot_init();

    char saved[sizeof(s_ap_pass)] = "";
    if (!nvs_get(NVS_NS, KEY_AP_PASS, saved, sizeof(saved)) || strcmp(saved, s_ap_pass) != 0)
        return ESP_FAIL;          /* not stored: it would change again at the next start */
    return ESP_OK;
}

void wifi_mgr_get_hotspot(char ssid[33], char password[WIFI_MGR_AP_PASS_LEN + 1])
{
    hotspot_init();
    memcpy(ssid, s_ap_ssid, 33);
    memcpy(password, s_ap_pass, sizeof(s_ap_pass));
}

/* ---- events ------------------------------------------------------------ */

static bool reason_is_auth(uint8_t r)
{
    return r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           r == WIFI_REASON_HANDSHAKE_TIMEOUT || r == WIFI_REASON_MIC_FAILURE;
}

static void retry_cb(TimerHandle_t t)
{
    (void)t;
    if (s_want_sta && !s_sta_up)
        esp_wifi_connect();
}

static void schedule_retry(void)
{
    static const uint16_t backoff_s[] = { 1, 2, 5, 10, 30 };
    int i = s_retry_n < 5 ? s_retry_n : 4;
    s_retry_n++;
    if (!s_retry_timer)
        s_retry_timer = xTimerCreate("wifi_retry", pdMS_TO_TICKS(1000), pdFALSE, NULL, retry_cb);
    if (s_retry_timer) {
        xTimerChangePeriod(s_retry_timer, pdMS_TO_TICKS(backoff_s[i] * 1000), 0);
        xTimerStart(s_retry_timer, 0);
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            if (s_want_sta)
                esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_CONNECTED:
            s_assoc_seen = true;
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *e = data;
            s_sta_up = false;
            s_sta_ip.addr = 0;
            if (!s_want_sta)
                break;
            ESP_LOGW(TAG, "Disconnected from '%s' (reason %d)", s_ssid, e->reason);
            if (s_connecting) {
                if (reason_is_auth(e->reason) && ++s_auth_fails >= AUTH_FAILS_MAX) {
                    s_last_error = WIFI_MGR_ERR_WRONG_PASSWORD;
                    xEventGroupSetBits(s_ev, BIT_FAIL);
                    break;
                }
                esp_wifi_connect();
            } else {
                schedule_retry();
            }
            break;
        }
        default:
            break;
        }
    } else if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            const ip_event_got_ip_t *e = data;
            s_sta_ip = e->ip_info.ip;
            s_sta_up = true;
            s_retry_n = 0;
            s_auth_fails = 0;
            s_last_error = WIFI_MGR_ERR_NONE;
            ESP_LOGI(TAG, "Connected to '%s', IP " IPSTR, s_ssid, IP2STR(&s_sta_ip));
            xEventGroupSetBits(s_ev, BIT_GOT_IP);
        } else if (id == IP_EVENT_STA_LOST_IP) {
            s_sta_up = false;
            s_sta_ip.addr = 0;
        }
    }
}

/* ---- bring-up / tear-down ---------------------------------------------- */

static esp_err_t base_init(void)
{
    if (s_base_init)
        return ESP_OK;
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
        return e;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
        return e;
    s_ev = xEventGroupCreate();
    if (!s_ev)
        return ESP_ERR_NO_MEM;
    migrate_legacy();
    s_base_init = true;
    return ESP_OK;
}

static void mdns_start(void)
{
    if (s_mdns)
        return;
    if (mdns_init() != ESP_OK)
        return;
    mdns_hostname_set(WIFI_MGR_HOSTNAME);
    mdns_instance_name_set("Josho");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    s_mdns = true;
}

static void mdns_stop(void)
{
    if (s_mdns) {
        mdns_free();
        s_mdns = false;
    }
}

static void set_sta_config(void)
{
    wifi_config_t c = {0};
    /* ssid[32] / password[64] need no terminator when full */
    memcpy(c.sta.ssid, s_ssid, strnlen(s_ssid, sizeof(c.sta.ssid)));
    memcpy(c.sta.password, s_pass, strnlen(s_pass, sizeof(c.sta.password)));
    c.sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    c.sta.pmf_cfg.capable = true;
    c.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &c);
}

static esp_err_t wifi_up(wifi_mode_t mode)
{
    const bool sta = (mode == WIFI_MODE_STA || mode == WIFI_MODE_APSTA);
    const bool ap = (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA);

    if (ap)
        hotspot_init();
    if (sta && !s_sta) {
        s_sta = esp_netif_create_default_wifi_sta();
        if (s_sta)
            esp_netif_set_hostname(s_sta, WIFI_MGR_HOSTNAME);
    }
    if (ap && !s_ap)
        s_ap = esp_netif_create_default_wifi_ap();
    if ((sta && !s_sta) || (ap && !s_ap))
        return ESP_ERR_NO_MEM;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t e = esp_wifi_init(&cfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(e));
        return e;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM); /* credentials live in our own NVS */
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, &s_h_wifi);
    esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, &s_h_ip);

    esp_wifi_set_mode(mode);
    if (ap) {
        wifi_config_t c = {0};
        size_t sl = strnlen(s_ap_ssid, sizeof(c.ap.ssid));
        memcpy(c.ap.ssid, s_ap_ssid, sl);
        c.ap.ssid_len = (uint8_t)sl;
        memcpy(c.ap.password, s_ap_pass, strlen(s_ap_pass));
        c.ap.channel = 1;
        c.ap.max_connection = 8;
        c.ap.authmode = WIFI_AUTH_WPA2_PSK;
        c.ap.pmf_cfg.capable = true;
        esp_wifi_set_config(WIFI_IF_AP, &c);
    }
    if (sta && s_want_sta)
        set_sta_config();

    e = esp_wifi_start();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(e));
        return e;
    }
    esp_wifi_set_ps(WIFI_PS_NONE);
    s_hotspot = ap;
    s_running = true;
    return ESP_OK;
}

static void wifi_down(void)
{
    s_want_sta = false;
    s_connecting = false;
    if (s_retry_timer)
        xTimerStop(s_retry_timer, 0);
    mdns_stop();
    if (s_running) {
        esp_wifi_stop();
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_h_wifi);
        esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, s_h_ip);
        esp_wifi_deinit();
    }
    if (s_sta) {
        esp_netif_destroy_default_wifi(s_sta);
        s_sta = NULL;
    }
    if (s_ap) {
        esp_netif_destroy_default_wifi(s_ap);
        s_ap = NULL;
    }
    s_running = false;
    s_hotspot = false;
    s_sta_up = false;
    s_sta_ip.addr = 0;
    tft_display_keep_awake(false);
}

/* Start connecting (STA must be part of the current mode) and wait. */
static bool connect_and_wait(void)
{
    s_auth_fails = 0;
    s_assoc_seen = false;
    s_retry_n = 0;
    xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_FAIL);
    s_connecting = true;
    s_want_sta = true;
    set_sta_config();
    esp_wifi_connect();

    EventBits_t b = xEventGroupWaitBits(s_ev, BIT_GOT_IP | BIT_FAIL, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(WIFI_MGR_CONNECT_TIMEOUT_MS));
    s_connecting = false;
    if (b & BIT_GOT_IP)
        return true;
    if (!(b & BIT_FAIL))
        s_last_error = s_assoc_seen ? WIFI_MGR_ERR_TIMEOUT : WIFI_MGR_ERR_NOT_FOUND;
    return false;
}

/* ---- public ------------------------------------------------------------ */

esp_err_t wifi_mgr_start(wifi_mgr_mode_t mode)
{
    if (s_running)
        wifi_mgr_stop();
    esp_err_t e = base_init();
    if (e != ESP_OK)
        return e;

    s_last_error = WIFI_MGR_ERR_NONE;
    const bool have = load_credentials(s_ssid, s_pass);

    if (mode == WIFI_MGR_HOTSPOT)
        return wifi_up(WIFI_MODE_AP);

    if (!have) {
        s_last_error = WIFI_MGR_ERR_NO_CREDENTIALS;
        if (mode == WIFI_MGR_PREFER_STA)
            return wifi_up(WIFI_MODE_AP);
        return ESP_ERR_NOT_FOUND;
    }

    if (mode == WIFI_MGR_STA_AND_HOTSPOT) {
        e = wifi_up(WIFI_MODE_APSTA);
        if (e != ESP_OK)
            return e;
        mdns_start();
        if (!connect_and_wait()) {
            ESP_LOGW(TAG, "'%s' not reachable yet (%s), retrying in background", s_ssid,
                     wifi_mgr_error_text(s_last_error));
            s_want_sta = true;
            schedule_retry();
        }
        return ESP_OK;
    }

    /* PREFER_STA / REQUIRE_STA */
    e = wifi_up(WIFI_MODE_STA);
    if (e != ESP_OK)
        return e;
    if (connect_and_wait()) {
        mdns_start();
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Could not connect to '%s': %s", s_ssid, wifi_mgr_error_text(s_last_error));
    wifi_mgr_error_t err = s_last_error;
    wifi_down();
    s_last_error = err;
    if (mode == WIFI_MGR_REQUIRE_STA)
        return ESP_FAIL;
    return wifi_up(WIFI_MODE_AP);
}

void wifi_mgr_stop(void)
{
    wifi_down();
}

esp_err_t wifi_mgr_setup_begin(void)
{
    if (s_running)
        wifi_mgr_stop();
    esp_err_t e = base_init();
    if (e != ESP_OK)
        return e;
    s_last_error = WIFI_MGR_ERR_NONE;
    s_want_sta = false;
    return wifi_up(WIFI_MODE_APSTA);
}

esp_err_t wifi_mgr_setup_try(const char *ssid, const char *password,
                             wifi_mgr_error_t *err, esp_ip4_addr_t *ip)
{
    if (!s_running || !s_sta)
        return ESP_ERR_INVALID_STATE;
    s_want_sta = false;
    esp_wifi_disconnect();
    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
    snprintf(s_pass, sizeof(s_pass), "%s", password ? password : "");
    s_last_error = WIFI_MGR_ERR_NONE;

    bool ok = connect_and_wait();
    if (!ok) {
        s_want_sta = false;
        esp_wifi_disconnect();
        if (err)
            *err = s_last_error;
        return ESP_FAIL;
    }
    esp_err_t e = save_credentials(s_ssid, s_pass);
    if (e != ESP_OK)
        ESP_LOGE(TAG, "Saving credentials failed: %s", esp_err_to_name(e));
    mdns_start();
    if (err)
        *err = WIFI_MGR_ERR_NONE;
    if (ip)
        *ip = s_sta_ip;
    return e;
}

static int cmp_rssi(const void *a, const void *b)
{
    return ((const wifi_ap_record_t *)b)->rssi - ((const wifi_ap_record_t *)a)->rssi;
}

esp_err_t wifi_mgr_scan(wifi_ap_record_t *recs, uint16_t *n)
{
    if (!s_running || !s_sta)
        return ESP_ERR_INVALID_STATE;
    wifi_scan_config_t sc = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 100, .max = 200 },
    };
    esp_err_t e = esp_wifi_scan_start(&sc, true);
    if (e != ESP_OK) {
        *n = 0;
        return e;
    }
    e = esp_wifi_scan_get_ap_records(n, recs);
    if (e == ESP_OK)
        qsort(recs, *n, sizeof(*recs), cmp_rssi);
    return e;
}

void wifi_mgr_get_status(wifi_mgr_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->running = s_running;
    st->sta_connected = s_running && s_sta_up;
    st->hotspot = s_running && s_hotspot;
    st->last_error = s_last_error;
    snprintf(st->sta_ssid, sizeof(st->sta_ssid), "%s", s_ssid);
    st->sta_ip = s_sta_ip;
    if (st->sta_connected) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
            st->rssi = ap.rssi;
    }
    if (st->hotspot) {
        memcpy(st->ap_ssid, s_ap_ssid, sizeof(st->ap_ssid));
        memcpy(st->ap_password, s_ap_pass, sizeof(st->ap_password));
        esp_netif_ip_info_t ip;
        if (s_ap && esp_netif_get_ip_info(s_ap, &ip) == ESP_OK)
            st->ap_ip = ip.ip;
        wifi_sta_list_t list;
        if (esp_wifi_ap_get_sta_list(&list) == ESP_OK)
            st->ap_clients = (uint8_t)list.num;
    }
}

esp_netif_t *wifi_mgr_sta_netif(void) { return s_sta; }
esp_netif_t *wifi_mgr_ap_netif(void) { return s_ap; }

const char *wifi_mgr_error_text(wifi_mgr_error_t err)
{
    switch (err) {
    case WIFI_MGR_ERR_NO_CREDENTIALS: return "No WiFi saved";
    case WIFI_MGR_ERR_NOT_FOUND:      return "WiFi not found";
    case WIFI_MGR_ERR_WRONG_PASSWORD: return "Wrong WiFi password";
    case WIFI_MGR_ERR_TIMEOUT:        return "WiFi: no connection";
    default:                          return "";
    }
}

bool wifi_mgr_http_auth(httpd_req_t *req)
{
    char ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1];
    wifi_mgr_get_hotspot(ap_ssid, ap_pass);

    char cred[sizeof(WIFI_MGR_WEB_USER) + sizeof(ap_pass) + 1];
    snprintf(cred, sizeof(cred), WIFI_MGR_WEB_USER ":%s", ap_pass);
    char expect[6 + 48] = "Basic ";
    size_t olen = 0;
    bool ok = false;
    if (mbedtls_base64_encode((unsigned char *)expect + 6, sizeof(expect) - 6, &olen,
                              (const unsigned char *)cred, strlen(cred)) == 0) {
        char hdr[96];
        size_t hl = httpd_req_get_hdr_value_len(req, "Authorization");
        if (hl == 6 + olen && hl < sizeof(hdr) &&
            httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK) {
            unsigned char diff = 0; /* constant time */
            for (size_t i = 0; i < hl; i++)
                diff |= (unsigned char)(hdr[i] ^ expect[i]);
            ok = (diff == 0);
        }
    }
    memset(cred, 0, sizeof(cred));
    if (ok)
        return true;
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Josho\", charset=\"UTF-8\"");
    httpd_resp_send(req, "Unauthorized", HTTPD_RESP_USE_STRLEN);
    return false;
}

void wifi_mgr_display_login(void)
{
    char ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1], line[40];
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    if (st.hotspot) {
        snprintf(line, sizeof(line), "Login: " WIFI_MGR_WEB_USER " + PW");
    } else {
        wifi_mgr_get_hotspot(ap_ssid, ap_pass);
        snprintf(line, sizeof(line), "Login: " WIFI_MGR_WEB_USER "/%s", ap_pass);
    }
    tft_display_println(line, THEME_TEXT);
}

/* One display line (26 characters at 6 px); longer text ends in ".." */
#define LINE_CHARS 26

static void println_fit(const char *text, uint16_t color)
{
    char line[LINE_CHARS + 1];
    if (strlen(text) > LINE_CHARS) {
        memcpy(line, text, LINE_CHARS - 2);
        strcpy(line + LINE_CHARS - 2, "..");
        text = line;
    }
    tft_display_println(text, color);
}

void wifi_mgr_display_connecting(void)
{
    char ssid[33];
    if (wifi_mgr_get_saved_ssid(ssid, sizeof(ssid)) == ESP_OK && ssid[0]) {
        tft_display_println("Connecting to:", THEME_WARN);
        println_fit(ssid, THEME_INFO);
    } else {
        tft_display_println("Starting hotspot...", THEME_WARN);
    }
}

void wifi_mgr_display_info(const char *path)
{
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    if (!path)
        path = "";
    char line[48];

    if (st.sta_connected) {
        snprintf(line, sizeof(line), "WiFi: %s", st.sta_ssid);
        tft_display_println(line, THEME_INFO);
        snprintf(line, sizeof(line), IPSTR "%s", IP2STR(&st.sta_ip), path);
        tft_display_println(line, THEME_INFO);
        snprintf(line, sizeof(line), WIFI_MGR_HOSTNAME ".local%s", path);
        tft_display_println(line, THEME_INFO);
        return;
    }
    if (st.hotspot) {
        /* Fell back from the saved network: say which one and why */
        const char *why = NULL;
        switch (st.last_error) {
        case WIFI_MGR_ERR_NOT_FOUND:      why = "Not found"; break;
        case WIFI_MGR_ERR_WRONG_PASSWORD: why = "Wrong PW"; break;
        case WIFI_MGR_ERR_TIMEOUT:        why = "No connection"; break;
        default: break;
        }
        if (why) {
            snprintf(line, sizeof(line), "%s: %s", why, s_ssid);
            println_fit(line, THEME_WARN);
        }
        snprintf(line, sizeof(line), "Hotspot: %s", st.ap_ssid);
        tft_display_println(line, THEME_INFO);
        snprintf(line, sizeof(line), "PW: %s", st.ap_password);
        tft_display_println(line, THEME_INFO);
        tft_display_keep_awake(true); /* until WiFi stops: the password is being typed off the screen */
        snprintf(line, sizeof(line), IPSTR "%s", IP2STR(&st.ap_ip), path);
        tft_display_println(line, THEME_INFO);
        return;
    }
    tft_display_println(st.last_error ? wifi_mgr_error_text(st.last_error) : "WiFi off", THEME_WARN);
}
