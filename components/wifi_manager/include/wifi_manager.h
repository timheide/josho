#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

/*
 * Central WiFi handling for all Josho apps.
 *
 * - One saved network (SSID + password), set up via the menu entry
 *   "WiFi Setup" (wifi_setup_*), removed via wifi_mgr_clear_credentials().
 * - The stick's own hotspot is "Josho-XXXX" (last MAC bytes) with an
 *   8-letter lowercase password that is generated once and kept, even when
 *   the saved network is cleared.
 * - Apps only say what they need (wifi_mgr_mode_t); this module owns
 *   esp_wifi, the netifs, reconnects and mDNS ("josho.local").
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MGR_HOSTNAME        "josho"
#define WIFI_MGR_CONNECT_TIMEOUT_MS 15000
#define WIFI_MGR_WEB_USER        "josho"

/* Length of a newly created hotspot password (= web login password).
 * 12 characters from 32 make 60 bits. A password saved by an older
 * version (8 letters) stays valid until "New Password" replaces it. */
#define WIFI_MGR_AP_PASS_LEN 12

typedef enum {
    WIFI_MGR_PREFER_STA,       /* saved network if possible, otherwise own hotspot */
    WIFI_MGR_REQUIRE_STA,      /* saved network only; fails without one */
    WIFI_MGR_HOTSPOT,          /* own hotspot only */
    WIFI_MGR_STA_AND_HOTSPOT,  /* saved network and own hotspot together (repeater) */
} wifi_mgr_mode_t;

typedef enum {
    WIFI_MGR_ERR_NONE = 0,
    WIFI_MGR_ERR_NO_CREDENTIALS,
    WIFI_MGR_ERR_NOT_FOUND,       /* network not in range */
    WIFI_MGR_ERR_WRONG_PASSWORD,
    WIFI_MGR_ERR_TIMEOUT,         /* associated but no IP, or gave up */
} wifi_mgr_error_t;

typedef struct {
    bool running;
    bool sta_connected;           /* connected to the saved network with an IP */
    bool hotspot;                 /* own hotspot is up */
    char sta_ssid[33];
    esp_ip4_addr_t sta_ip;
    int8_t rssi;
    char ap_ssid[33];
    char ap_password[WIFI_MGR_AP_PASS_LEN + 1];
    esp_ip4_addr_t ap_ip;
    uint8_t ap_clients;
    wifi_mgr_error_t last_error;  /* why the saved network was not used */
} wifi_mgr_status_t;

/* Start WiFi for an app. Blocks up to WIFI_MGR_CONNECT_TIMEOUT_MS while
 * connecting. Returns ESP_OK when the requested mode is up:
 *   PREFER_STA        always OK (falls back to the hotspot)
 *   REQUIRE_STA       ESP_ERR_NOT_FOUND without saved network, ESP_FAIL if
 *                     the connection failed (see status.last_error)
 *   STA_AND_HOTSPOT   ESP_ERR_NOT_FOUND without saved network; if the
 *                     network is not reachable yet the hotspot still runs
 *                     and reconnects continue in the background (ESP_OK)
 * After a connection was established, it is re-established automatically. */
esp_err_t wifi_mgr_start(wifi_mgr_mode_t mode);
void      wifi_mgr_stop(void);

void wifi_mgr_get_status(wifi_mgr_status_t *st);
esp_netif_t *wifi_mgr_sta_netif(void);
esp_netif_t *wifi_mgr_ap_netif(void);
const char *wifi_mgr_error_text(wifi_mgr_error_t err);

/* Prints the network block of an app screen: either
 *   "WiFi: <ssid>" / "<ip>" / "josho.local"
 * or
 *   "Hotspot: Josho-XXXX" / "PW: <password>" / "192.168.4.1"
 * path is appended to the address lines (e.g. "/files"), may be NULL. */
void wifi_mgr_display_info(const char *path);

/* Prints what wifi_mgr_start() is about to do: "Connecting to:" and the
 * saved network's name, or "Starting hotspot..." without one. */
void wifi_mgr_display_connecting(void);

/* Web login of all apps: HTTP Basic auth with user WIFI_MGR_WEB_USER and
 * the hotspot password. Returns true when authorised; otherwise sends a
 * 401 response and returns false. */
bool wifi_mgr_http_auth(httpd_req_t *req);

/* Prints the login line of an app screen ("Login: josho + PW" on the
 * hotspot, "Login: josho/<password>" in the saved network). */
void wifi_mgr_display_login(void);

/* Saved network */
bool      wifi_mgr_has_credentials(void);
esp_err_t wifi_mgr_get_saved_ssid(char *ssid, size_t len);
esp_err_t wifi_mgr_clear_credentials(void);

/* Own hotspot credentials (password is created on first use). */
void wifi_mgr_get_hotspot(char ssid[33], char password[WIFI_MGR_AP_PASS_LEN + 1]);

/* Replace the hotspot password (= web login password) with a new random
 * one. Only while WiFi is off (from the menu); devices that knew the old
 * password have to be connected again. */
esp_err_t wifi_mgr_new_hotspot_password(void);

/* ---- "WiFi Setup": hotspot + captive portal -- ---------------------- */

typedef enum {
    WIFI_SETUP_WAITING,   /* portal up, waiting for the user */
    WIFI_SETUP_TESTING,   /* trying the entered network */
    WIFI_SETUP_DONE,      /* connected and saved */
    WIFI_SETUP_FAILED,    /* see error */
} wifi_setup_state_t;

esp_err_t wifi_setup_start(void);   /* draws its own screen */
void      wifi_setup_stop(void);
bool      wifi_setup_is_running(void);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_MANAGER_H */
