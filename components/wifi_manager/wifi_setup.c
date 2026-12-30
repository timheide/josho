/*
 * "WiFi Setup": the stick opens its hotspot with a captive portal.
 * The user picks a network and enters the password; the stick tries it
 * while the hotspot keeps running and only saves it if it works.
 */
#include "wifi_mgr_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "tft_display.h"

static const char *TAG = "wifi_setup";

#define MAX_NETS 20

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool open;
} net_t;

static bool s_running;
static httpd_handle_t s_server;
static volatile wifi_setup_state_t s_state;
static wifi_mgr_error_t s_err;
static char s_try_ssid[33];
static char s_try_pass[65];
static esp_ip4_addr_t s_ip;
static net_t s_nets[MAX_NETS];
static int s_nnets;
static TaskHandle_t s_test_task;

/* ---- display ----------------------------------------------------------- */

static void draw_screen(void)
{
    char ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1], line[48];
    wifi_mgr_get_hotspot(ap_ssid, ap_pass);

    tft_ui_title("WiFi Setup");

    switch (s_state) {
    case WIFI_SETUP_TESTING:
        tft_display_println("Testing:", THEME_TEXT);
        tft_display_println(s_try_ssid, THEME_INFO);
        tft_display_println("...", THEME_WARN);
        return;
    case WIFI_SETUP_DONE:
        tft_display_println("Saved:", THEME_OK);
        tft_display_println(s_try_ssid, THEME_OK);
        snprintf(line, sizeof(line), "IP " IPSTR, IP2STR(&s_ip));
        tft_display_println(line, THEME_OK);
        tft_display_println("", THEME_TEXT);
        tft_ui_action("Exit");
        return;
    case WIFI_SETUP_FAILED:
        tft_display_println(wifi_mgr_error_text(s_err), THEME_ERR);
        tft_display_println("Try again in browser:", THEME_TEXT);
        break;
    default:
        tft_display_println("Connect to:", THEME_TEXT);
        break;
    }
    tft_display_println(ap_ssid, THEME_INFO);
    snprintf(line, sizeof(line), "PW: %s", ap_pass);
    tft_display_println(line, THEME_INFO);
    tft_display_println("then 192.168.4.1", THEME_TEXT);
    tft_ui_action("Exit");
}

/* ---- captive DNS: every name resolves to 192.168.4.1 ------------------- */

static int s_dns_sock = -1;
static TaskHandle_t s_dns_task;
static volatile bool s_dns_run;

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t rx[512], tx[512 + 16];
    while (s_dns_run) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int len = recvfrom(s_dns_sock, rx, sizeof(rx), 0, (struct sockaddr *)&cli, &clen);
        if (len < 12)
            continue;
        int qd = (rx[4] << 8) | rx[5];
        if (qd == 0)
            continue;
        memcpy(tx, rx, len);
        tx[2] = 0x81; tx[3] = 0x80;                 /* response, recursion available */
        tx[6] = rx[4]; tx[7] = rx[5];               /* answers = questions */
        tx[8] = tx[9] = tx[10] = tx[11] = 0;
        int off = len;
        for (int i = 0; i < qd && off + 16 <= (int)sizeof(tx); i++) {
            static const uint8_t ans[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1 };
            memcpy(tx + off, ans, sizeof(ans));
            off += sizeof(ans);
        }
        sendto(s_dns_sock, tx, off, 0, (struct sockaddr *)&cli, clen);
    }
    close(s_dns_sock);
    s_dns_sock = -1;
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void dns_start(void)
{
    s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_sock < 0)
        return;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s_dns_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(s_dns_sock);
        s_dns_sock = -1;
        return;
    }
    s_dns_run = true;
    xTaskCreate(dns_task, "setup_dns", 3072, NULL, 5, &s_dns_task);
}

static void dns_stop(void)
{
    if (!s_dns_run)
        return;
    s_dns_run = false;
    if (s_dns_sock >= 0)
        shutdown(s_dns_sock, SHUT_RDWR);
    for (int i = 0; i < 50 && s_dns_task; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
}

/* ---- helpers ----------------------------------------------------------- */

static void url_decode(char *s)
{
    char *d = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') {
            *d++ = ' ';
        } else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char h[3] = { p[1], p[2], 0 };
            *d++ = (char)strtol(h, NULL, 16);
            p += 2;
        } else {
            *d++ = *p;
        }
    }
    *d = '\0';
}

static void send_escaped(httpd_req_t *req, const char *s)
{
    char buf[200];
    size_t n = 0;
    for (; *s; s++) {
        const char *rep = NULL;
        switch (*s) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        }
        size_t need = rep ? strlen(rep) : 1;
        if (n + need >= sizeof(buf)) {
            buf[n] = 0;
            httpd_resp_sendstr_chunk(req, buf);
            n = 0;
        }
        if (rep) {
            memcpy(buf + n, rep, need);
            n += need;
        } else {
            buf[n++] = *s;
        }
    }
    buf[n] = 0;
    if (n)
        httpd_resp_sendstr_chunk(req, buf);
}

static void do_scan(void)
{
    wifi_ap_record_t *recs = calloc(MAX_NETS * 2, sizeof(*recs));
    if (!recs)
        return;
    uint16_t n = MAX_NETS * 2;
    s_nnets = 0;
    if (wifi_mgr_scan(recs, &n) == ESP_OK) {
        for (int i = 0; i < n && s_nnets < MAX_NETS; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (!ssid[0])
                continue;
            bool dup = false;
            for (int j = 0; j < s_nnets; j++)
                dup |= strcmp(s_nets[j].ssid, ssid) == 0;
            if (dup)
                continue; /* list sorted by RSSI: first one is the strongest */
            snprintf(s_nets[s_nnets].ssid, sizeof(s_nets[0].ssid), "%s", ssid);
            s_nets[s_nnets].rssi = recs[i].rssi;
            s_nets[s_nnets].open = recs[i].authmode == WIFI_AUTH_OPEN;
            s_nnets++;
        }
    }
    free(recs);
    ESP_LOGI(TAG, "Scan: %d networks", s_nnets);
}

/* ---- web pages --------------------------------------------------------- */

/* Same look as the file manager and the Rubber Ducky page. */
static const char *HEAD =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Josho - WiFi Setup</title><style>"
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
    "background:linear-gradient(180deg,#fff 10%,var(--title) 45%,var(--accent) 95%);"
    "-webkit-background-clip:text;background-clip:text;color:transparent}"
    ".badge{font-size:12px;padding:2px 8px;border-radius:10px;"
    "border:1px solid var(--line);color:var(--muted)}"
    ".rule{height:2px;margin:12px 0;border:0;"
    "background:linear-gradient(90deg,var(--accent),transparent)}"
    ".card{background:var(--surface);border-radius:8px;padding:12px 14px;margin-bottom:12px}"
    "h2{margin:0 0 8px;font-size:12px;font-weight:600;letter-spacing:.06em;"
    "text-transform:uppercase;color:var(--muted)}"
    "p{margin:0 0 10px}p:last-child{margin-bottom:0}"
    "a{color:var(--title)}"
    "label.n{display:flex;align-items:center;gap:8px;padding:9px 10px;margin:0 0 6px;"
    "background:var(--bg);border:1px solid var(--line);border-radius:6px;cursor:pointer}"
    "label.n .name{flex:1;min-width:0;word-break:break-all}"
    ".s{font-size:12px;color:var(--muted);white-space:nowrap}"
    ".s.good{color:var(--ok)}.s.weak{color:var(--warn)}"
    "input[type=text],input[type=password]{width:100%;font:inherit;color:var(--text);"
    "background:var(--bg);border:1px solid var(--line);border-radius:6px;"
    "padding:9px 10px;margin:0 0 8px}"
    "input:focus{outline:none;border-color:var(--title)}"
    "input[type=radio],input[type=checkbox]{accent-color:var(--accent)}"
    "label.show{display:flex;align-items:center;gap:8px;margin:0 0 12px;"
    "font-size:13px;color:var(--muted);cursor:pointer}"
    "button{width:100%;font:inherit;font-weight:600;color:#14041a;background:var(--accent);"
    "border:1px solid var(--accent);border-radius:6px;padding:10px 12px;cursor:pointer}"
    "button:hover{filter:brightness(1.15)}"
    ".ok{color:var(--ok)}.err{color:var(--err)}.muted{color:var(--muted)}"
    "</style>";

/* Everything up to the page content; extra_head goes into <head>. */
static void send_top(httpd_req_t *req, const char *extra_head)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, HEAD);
    if (extra_head)
        httpd_resp_sendstr_chunk(req, extra_head);
    httpd_resp_sendstr_chunk(req,
        "</head><body><main><header><h1>JOSHO</h1>"
        "<span class=\"badge\">WiFi Setup</span></header><hr class=\"rule\">");
}

static void send_bottom(httpd_req_t *req)
{
    httpd_resp_sendstr_chunk(req, "</main></body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t page_root(httpd_req_t *req)
{
    char line[160];
    send_top(req, NULL);

    char saved[33];
    if (wifi_mgr_get_saved_ssid(saved, sizeof(saved)) == ESP_OK) {
        httpd_resp_sendstr_chunk(req, "<section class=\"card\"><h2>Saved network</h2><p><b>");
        send_escaped(req, saved);
        httpd_resp_sendstr_chunk(req, "</b> <span class=\"muted\">&ndash; will be replaced</span></p></section>");
    }

    httpd_resp_sendstr_chunk(req, "<form method=\"POST\" action=\"/connect\">"
                                  "<section class=\"card\"><h2>Choose a network</h2>");
    if (s_nnets == 0)
        httpd_resp_sendstr_chunk(req, "<p class=\"muted\">No networks found.</p>");
    for (int i = 0; i < s_nnets; i++) {
        /* a word instead of dBm; the list is sorted strongest first */
        const char *sig = s_nets[i].rssi >= -60 ? "good" : s_nets[i].rssi >= -72 ? "ok" : "weak";
        httpd_resp_sendstr_chunk(req, "<label class=\"n\"><input type=\"radio\" name=\"ssid\" value=\"");
        send_escaped(req, s_nets[i].ssid);
        httpd_resp_sendstr_chunk(req, "\"><span class=\"name\">");
        send_escaped(req, s_nets[i].ssid);
        snprintf(line, sizeof(line), "</span><span class=\"s %s\">%s%s</span></label>",
                 sig, s_nets[i].open ? "open &middot; " : "", sig);
        httpd_resp_sendstr_chunk(req, line);
    }
    httpd_resp_sendstr_chunk(req,
        "<p><a href=\"/scan\">Scan again</a></p>"
        "<input type=\"text\" name=\"ssid_manual\" placeholder=\"or enter a name (hidden network)\" "
        "autocapitalize=\"off\" autocorrect=\"off\" spellcheck=\"false\">"
        "</section><section class=\"card\"><h2>Password</h2>"
        "<input type=\"password\" id=\"pw\" name=\"password\" placeholder=\"WiFi password\" "
        "autocapitalize=\"off\" autocorrect=\"off\" spellcheck=\"false\">"
        "<label class=\"show\"><input type=\"checkbox\" "
        "onchange=\"document.getElementById('pw').type=this.checked?'text':'password'\">"
        "Show password</label>"
        "<button type=\"submit\">Connect and save</button></section></form>");
    send_bottom(req);
    return ESP_OK;
}

static esp_err_t page_status(httpd_req_t *req)
{
    char line[200];
    send_top(req, s_state == WIFI_SETUP_TESTING ? "<meta http-equiv=\"refresh\" content=\"2\">" : NULL);
    httpd_resp_sendstr_chunk(req, "<section class=\"card\">");

    switch (s_state) {
    case WIFI_SETUP_TESTING:
        httpd_resp_sendstr_chunk(req, "<h2>Testing</h2><p>Testing the connection to <b>");
        send_escaped(req, s_try_ssid);
        httpd_resp_sendstr_chunk(req, "</b> &hellip;</p><p class=\"muted\">If this page stops responding, "
                                      "reconnect and check the display on the stick.</p>");
        break;
    case WIFI_SETUP_DONE:
        httpd_resp_sendstr_chunk(req, "<h2>Done</h2><p class=\"ok\">Connected and saved: <b>");
        send_escaped(req, s_try_ssid);
        snprintf(line, sizeof(line), "</b></p><p>IP in your network: " IPSTR "<br>Name: " WIFI_MGR_HOSTNAME ".local</p>"
                 "<p>Hold the button on the stick to finish.</p>", IP2STR(&s_ip));
        httpd_resp_sendstr_chunk(req, line);
        break;
    case WIFI_SETUP_FAILED:
        httpd_resp_sendstr_chunk(req, "<h2>Not connected</h2><p class=\"err\">");
        httpd_resp_sendstr_chunk(req, wifi_mgr_error_text(s_err));
        httpd_resp_sendstr_chunk(req, ": <b>");
        send_escaped(req, s_try_ssid);
        httpd_resp_sendstr_chunk(req, "</b></p><p>Nothing was saved.</p><p><a href=\"/\">Back to the list</a></p>");
        break;
    default:
        httpd_resp_sendstr_chunk(req, "<p><a href=\"/\">Back to the list</a></p>");
        break;
    }
    httpd_resp_sendstr_chunk(req, "</section>");
    send_bottom(req);
    return ESP_OK;
}

static esp_err_t h_scan(httpd_req_t *req)
{
    if (s_state != WIFI_SETUP_TESTING)
        do_scan();
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

static void test_task(void *arg)
{
    (void)arg;
    wifi_mgr_error_t err = WIFI_MGR_ERR_NONE;
    esp_ip4_addr_t ip = {0};
    esp_err_t r = wifi_mgr_setup_try(s_try_ssid, s_try_pass, &err, &ip);
    memset(s_try_pass, 0, sizeof(s_try_pass));
    if (r == ESP_OK) {
        s_ip = ip;
        s_state = WIFI_SETUP_DONE;
        ESP_LOGI(TAG, "Saved network '%s'", s_try_ssid);
    } else {
        s_err = err ? err : WIFI_MGR_ERR_TIMEOUT;
        s_state = WIFI_SETUP_FAILED;
        ESP_LOGW(TAG, "'%s' failed: %s", s_try_ssid, wifi_mgr_error_text(s_err));
    }
    if (s_running)
        draw_screen();
    s_test_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t h_connect(httpd_req_t *req)
{
    char body[512];
    int len = req->content_len < sizeof(body) - 1 ? (int)req->content_len : (int)sizeof(body) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0)
            return ESP_FAIL;
        got += r;
    }
    body[got] = '\0';

    char ssid[100] = "", manual[100] = "", pass[200] = "";
    httpd_query_key_value(body, "ssid", ssid, sizeof(ssid));
    httpd_query_key_value(body, "ssid_manual", manual, sizeof(manual));
    httpd_query_key_value(body, "password", pass, sizeof(pass));
    url_decode(ssid);
    url_decode(manual);
    url_decode(pass);
    const char *use = manual[0] ? manual : ssid;

    if (!use[0] || strlen(use) > 32 || strlen(pass) > 64 || (pass[0] && strlen(pass) < 8)) {
        send_top(req, NULL);
        httpd_resp_sendstr_chunk(req, "<section class=\"card\"><h2>Check your input</h2>"
                                      "<p class=\"err\">Please choose a network. The password has 8 to 64 "
                                      "characters (leave it empty for open networks).</p>"
                                      "<p><a href=\"/\">Back to the list</a></p></section>");
        send_bottom(req);
        return ESP_OK;
    }
    if (s_state == WIFI_SETUP_TESTING || s_test_task) {
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/status");
        return httpd_resp_send(req, NULL, 0);
    }

    snprintf(s_try_ssid, sizeof(s_try_ssid), "%.32s", use);   /* lengths checked above */
    snprintf(s_try_pass, sizeof(s_try_pass), "%.64s", pass);
    memset(pass, 0, sizeof(pass));
    s_state = WIFI_SETUP_TESTING;
    draw_screen();
    if (xTaskCreate(test_task, "wifi_test", 4096, NULL, 5, &s_test_task) != pdPASS) {
        s_err = WIFI_MGR_ERR_TIMEOUT;
        s_state = WIFI_SETUP_FAILED;
        draw_screen();
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/status");
    return httpd_resp_send(req, NULL, 0);
}

/* Any other URL (OS connectivity checks) -> setup page, so the phone or
 * laptop shows its "sign in to network" dialog. */
static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

/* ---- public ------------------------------------------------------------ */

esp_err_t wifi_setup_start(void)
{
    if (s_running)
        return ESP_OK;

    s_state = WIFI_SETUP_WAITING;
    s_err = WIFI_MGR_ERR_NONE;
    s_nnets = 0;

    tft_ui_title("WiFi Setup");
    tft_display_println("Starting hotspot...", THEME_WARN);

    esp_err_t e = wifi_mgr_setup_begin();
    if (e != ESP_OK) {
        tft_display_println("Start failed!", THEME_ERR);
        tft_ui_action("Back");
        return e;
    }
    do_scan(); /* before anyone is connected: scanning briefly pauses the hotspot */

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 6;
    cfg.lru_purge_enable = true;
    e = httpd_start(&s_server, &cfg);
    if (e != ESP_OK) {
        wifi_mgr_stop();
        tft_display_println("Web server error!", THEME_ERR);
        return e;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = page_root },
        { .uri = "/status", .method = HTTP_GET, .handler = page_status },
        { .uri = "/scan", .method = HTTP_GET, .handler = h_scan },
        { .uri = "/connect", .method = HTTP_POST, .handler = h_connect },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(s_server, &uris[i]);
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, h_404);

    dns_start();
    s_running = true;
    tft_display_keep_awake(true); /* the user is typing the password off the screen */
    draw_screen();
    ESP_LOGI(TAG, "Setup portal running");
    return ESP_OK;
}

void wifi_setup_stop(void)
{
    if (!s_running)
        return;
    s_running = false;
    tft_display_keep_awake(false);
    for (int i = 0; i < 200 && s_test_task; i++) /* let a running test finish */
        vTaskDelay(pdMS_TO_TICKS(100));
    dns_stop();
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    wifi_mgr_stop();
    memset(s_try_pass, 0, sizeof(s_try_pass));
    ESP_LOGI(TAG, "Setup portal stopped");
}

bool wifi_setup_is_running(void)
{
    return s_running;
}
