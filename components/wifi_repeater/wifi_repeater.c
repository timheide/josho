/*
 * WiFi repeater: upstream = the network saved under "WiFi Setup",
 * downstream = the stick's own hotspot, NAT (NAPT) in between.
 * WiFi itself (connect, reconnect, hotspot) is handled by wifi_manager.
 */
#include "wifi_repeater.h"
#include "wifi_manager.h"
#include "tft_display.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "dhcpserver/dhcpserver.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "WiFi_Repeater";

#define DISPLAY_PERIOD_MS 2000

static volatile bool s_running;
static bool s_napt;                    /* NAT is on */
static uint32_t s_client_dns;          /* DNS server the hotspot hands out */
static volatile TaskHandle_t s_display_task;
static httpd_handle_t s_server;
static esp_event_handler_instance_t s_ip_handler;
static esp_event_handler_instance_t s_wifi_handler;

/* ============================================================================
 * Upstream: NAT + DNS for hotspot clients
 * ==========================================================================*/

/* Hand out this DNS server to hotspot clients. Changing it restarts the
 * DHCP server, which forgets its leases, so only do that when the address
 * really changed, not on every reconnect to the same network. */
static void set_client_dns(esp_netif_t *ap, esp_netif_dns_info_t *dns)
{
    if (dns->ip.u_addr.ip4.addr == s_client_dns)
        return;
    esp_netif_dhcps_stop(ap);
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, dns);
    esp_netif_dhcps_start(ap);
    s_client_dns = dns->ip.u_addr.ip4.addr;
    ESP_LOGI(TAG, "DNS for clients: " IPSTR, IP2STR(&dns->ip.u_addr.ip4));
}

/* The saved network is connected: switch on NAT and pass on its DNS server. */
static void upstream_up(void)
{
    esp_netif_t *ap = wifi_mgr_ap_netif();
    esp_netif_t *sta = wifi_mgr_sta_netif();
    if (!ap || !sta)
        return;

    if (!s_napt) {
        esp_err_t ret = esp_netif_napt_enable(ap);
        s_napt = (ret == ESP_OK);
        if (!s_napt)
            ESP_LOGE(TAG, "Failed to enable NAPT: %s", esp_err_to_name(ret));
    }

    esp_netif_dns_info_t dns = {0};
    if (esp_netif_get_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK ||
        dns.ip.u_addr.ip4.addr == 0) {
        dns.ip.u_addr.ip4.addr = esp_ip4addr_aton("8.8.8.8");
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        ESP_LOGW(TAG, "No upstream DNS, using 8.8.8.8 for clients");
    }
    set_client_dns(ap, &dns);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (!s_running)
        return;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        upstream_up();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "Client connected " MACSTR ", AID %d", MAC2STR(e->mac), e->aid);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "Client disconnected " MACSTR ", AID %d", MAC2STR(e->mac), e->aid);
    }
}

static void events_on(void)
{
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL, &s_ip_handler);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, &s_wifi_handler);
}

static void events_off(void)
{
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_ip_handler);
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_handler);
}

/* ============================================================================
 * Status web page
 * ==========================================================================*/

/* Same look as the file manager, the Rubber Ducky and the WiFi Setup page.
 * snprintf format: every literal % is doubled. */
static const char STATUS_HTML[] =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<meta http-equiv=\"refresh\" content=\"10\">"
    "<title>Josho - WiFi Repeater</title><style>"
    ":root{--bg:#0e0a1f;--surface:#1a1236;--raised:#251a4a;--line:#382a66;"
    "--text:#e6e2ff;--muted:#8c86bd;--title:#7bebff;--accent:#ff29d6;"
    "--ok:#5affb5;--warn:#ffc25a;--err:#ff4d6b}"
    "*{box-sizing:border-box}html,body{margin:0}"
    "body{background:var(--bg) linear-gradient(180deg,#1a0b3a 0,var(--bg) 320px) no-repeat;"
    "color:var(--text);min-height:100vh;"
    "font:15px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif}"
    "main{max-width:460px;margin:0 auto;padding:16px}"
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
    "p{margin:0 0 10px}p:last-child{margin-bottom:0}"
    "dl{display:grid;grid-template-columns:auto 1fr;gap:4px 14px;margin:0}"
    "dt{color:var(--muted)}dd{margin:0;word-break:break-all}"
    ".ok{color:var(--ok)}.warn{color:var(--warn)}.err{color:var(--err)}.muted{color:var(--muted)}"
    "</style></head><body><main>"
    "<header><h1>JOSHO</h1><span class=\"badge\">WiFi Repeater</span></header>"
    "<hr class=\"rule\">"
    "<section class=\"card\"><h2>Your WiFi</h2><dl>"
    "<dt>Status</dt><dd class=\"%s\">%s</dd>"
    "<dt>Network</dt><dd>%s</dd>"
    "<dt>Address</dt><dd>%s</dd>"
    "<dt>Signal</dt><dd>%d dBm</dd>"
    "</dl></section>"
    "<section class=\"card\"><h2>Hotspot</h2><dl>"
    "<dt>Network</dt><dd>%s</dd>"
    "<dt>Address</dt><dd>%s</dd>"
    "<dt>Devices</dt><dd>%d</dd>"
    "<dt>Sharing</dt><dd class=\"%s\">%s</dd>"
    "</dl></section>"
    "<p class=\"muted\">The WiFi to share is chosen on the stick under &ldquo;WiFi Setup&rdquo;.</p>"
    "</main></body></html>";

static void html_escape(const char *in, char *out, size_t len)
{
    size_t n = 0;
    for (; *in && n + 6 < len; in++) {
        const char *rep = NULL;
        switch (*in) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        }
        if (rep) {
            size_t l = strlen(rep);
            memcpy(out + n, rep, l);
            n += l;
        } else {
            out[n++] = *in;
        }
    }
    out[n] = '\0';
}

static esp_err_t status_handler(httpd_req_t *req)
{
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);

    char sta_ip[16] = "-", ap_ip[16];
    if (st.sta_connected)
        snprintf(sta_ip, sizeof(sta_ip), IPSTR, IP2STR(&st.sta_ip));
    snprintf(ap_ip, sizeof(ap_ip), IPSTR, IP2STR(&st.ap_ip));
    char ssid[200], ap_ssid[200];
    html_escape(st.sta_ssid, ssid, sizeof(ssid));
    html_escape(st.ap_ssid, ap_ssid, sizeof(ap_ssid));

    char *html = malloc(4096);
    if (!html) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_OK;
    }
    snprintf(html, 4096, STATUS_HTML,
             st.sta_connected ? "ok" : "warn",
             st.sta_connected ? "connected" : "not connected",
             ssid, sta_ip, st.sta_connected ? st.rssi : 0,
             ap_ssid, ap_ip, st.ap_clients,
             s_napt ? "ok" : "warn",
             s_napt ? "on" : "off");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

/* Status page on the hotspot (http://192.168.4.1/) and in the saved network */
static void web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.max_uri_handlers = 4;
    config.lru_purge_enable = true;
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(ret));
        s_server = NULL;
        return;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = status_handler },
        { .uri = "/repeater", .method = HTTP_GET, .handler = status_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(s_server, &uris[i]);
}

/* ============================================================================
 * Display
 * ==========================================================================*/

/* Live status below the title bar (drawn once by wifi_repeater_init),
 * redrawn in place without clearing, so nothing flickers. Each line is
 * padded to 25 characters: old text is overwritten and nothing wraps. */
#define STATUS_X 4
#define STATUS_Y 14     /* first line below the title bar */

static void status_line(int row, uint16_t color, const char *text)
{
    char buf[26];
    snprintf(buf, sizeof(buf), "%-25.25s", text);
    tft_display_set_text_color(color, THEME_BG);
    tft_display_set_cursor(STATUS_X, STATUS_Y + row * tft_display_line_height());
    tft_display_print(buf, color);
}

static void draw_status(void)
{
    static bool blink;
    blink = !blink;

    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    char buf[64];

    /* blinking dot in the title bar: mint = upstream up, amber = waiting */
    const uint16_t dot = !blink ? THEME_BG : st.sta_connected ? THEME_OK : THEME_WARN;
    tft_fill_rect(TFT_WIDTH - 6, 4, 4, 4, dot);

    /* row 0: the saved network, or why it is not connected */
    if (st.sta_connected) {
        snprintf(buf, sizeof(buf), "WiFi: %s", st.sta_ssid);
        status_line(0, THEME_OK, buf);
    } else {
        status_line(0, THEME_WARN,
                    st.last_error ? wifi_mgr_error_text(st.last_error) : "Connecting...");
    }

    /* row 1: hotspot clients and upstream signal */
    if (st.sta_connected && !s_napt) {
        status_line(1, THEME_ERR, "Sharing failed");
    } else if (st.sta_connected) {
        const char *signal = st.rssi >= -60 ? "good" : st.rssi >= -72 ? "ok" : "weak";
        snprintf(buf, sizeof(buf), "Devices: %d  Signal: %s", st.ap_clients, signal);
        status_line(1, THEME_INFO, buf);
    } else {
        snprintf(buf, sizeof(buf), "Devices: %d", st.ap_clients);
        status_line(1, THEME_INFO, buf);
    }

    /* row 2: where the status page is in the saved network */
    if (st.sta_connected) {
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&st.sta_ip));
        status_line(2, THEME_INFO, buf);
    } else {
        status_line(2, THEME_INFO, "");
    }

    /* rows 3-5: how to join, and the status page for hotspot clients */
    snprintf(buf, sizeof(buf), "Hotspot: %s", st.ap_ssid);
    status_line(3, THEME_TEXT, buf);
    snprintf(buf, sizeof(buf), "PW: %s", st.ap_password);
    status_line(4, THEME_TEXT, buf);
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&st.ap_ip));
    status_line(5, THEME_TEXT, buf);
}

/* Redraws the status every DISPLAY_PERIOD_MS. It sleeps in short steps so
 * that leaving the repeater does not have to wait for a whole period. */
#define DISPLAY_STEP_MS 50

static void display_task(void *arg)
{
    (void)arg;
    while (s_running) {
        draw_status();
        for (int ms = 0; ms < DISPLAY_PERIOD_MS && s_running; ms += DISPLAY_STEP_MS)
            vTaskDelay(pdMS_TO_TICKS(DISPLAY_STEP_MS));
    }
    s_display_task = NULL;
    vTaskDelete(NULL);
}

/* ============================================================================
 * Start / stop
 * ==========================================================================*/

esp_err_t wifi_repeater_init(void)
{
    if (s_running) {
        ESP_LOGW(TAG, "Repeater already running");
        return ESP_OK;
    }

    tft_ui_title("WiFi Repeater");

    char ssid[33];
    if (wifi_mgr_get_saved_ssid(ssid, sizeof(ssid)) != ESP_OK) {
        tft_display_println("No WiFi saved.", THEME_WARN);
        tft_display_println("Use \"WiFi Setup\"", THEME_TEXT);
        tft_display_println("in the menu first.", THEME_TEXT);
        tft_display_println("", THEME_TEXT);
        tft_ui_action("Back");
        return ESP_ERR_NOT_FOUND;
    }
    tft_display_println("Connecting to:", THEME_TEXT);
    tft_display_println(ssid, THEME_INFO);

    /* Listen before WiFi starts, so that the first GOT_IP is not missed. */
    esp_err_t ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
        return ret;
    s_napt = false;
    s_client_dns = 0;
    s_running = true;
    events_on();

    ret = wifi_mgr_start(WIFI_MGR_STA_AND_HOTSPOT);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi start failed: %s", esp_err_to_name(ret));
        s_running = false;
        events_off();
        tft_display_println("Start failed!", THEME_ERR);
        tft_ui_action("Back");
        return ret;
    }

    /* Normally the event handler has done this already. */
    wifi_mgr_status_t st;
    wifi_mgr_get_status(&st);
    if (st.sta_connected && !s_napt)
        upstream_up();

    web_server_start();
    tft_ui_title("WiFi Repeater");
    tft_ui_action("Exit");
    TaskHandle_t task = NULL;
    if (xTaskCreate(display_task, "repeater_disp", 4096, NULL, 5, &task) == pdPASS)
        s_display_task = task;
    else
        draw_status();    /* at least once; the repeater itself works without it */

    ESP_LOGI(TAG, "WiFi Repeater started (%s)", st.sta_connected ? "upstream connected" : "waiting for upstream");
    return ESP_OK;
}

void wifi_repeater_deinit(void)
{
    if (!s_running)
        return;

    ESP_LOGI(TAG, "Stopping WiFi Repeater...");
    s_running = false;
    /* The display task must be gone before the screen is used for anything else. */
    for (int i = 0; i < 100 && s_display_task; i++)
        vTaskDelay(pdMS_TO_TICKS(10));

    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    events_off();

    esp_netif_t *ap = wifi_mgr_ap_netif();
    if (s_napt && ap)
        esp_netif_napt_disable(ap);
    s_napt = false;

    wifi_mgr_stop();

    tft_ui_title("Repeater stopped");
    ESP_LOGI(TAG, "WiFi Repeater stopped");
}

bool wifi_repeater_is_running(void)
{
    return s_running;
}
