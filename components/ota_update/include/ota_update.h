#ifndef OTA_UPDATE_H
#define OTA_UPDATE_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Menu item "Update": installs a newer firmware from the project's releases.
 *
 * Only when the user starts it: it connects to the saved WiFi, reads the
 * version of the latest release and, if that is newer, offers to install it.
 * A downloaded firmware is activated only if its signature matches the
 * public key built into this firmware (ota_pubkey.h, see
 * tools/sign_update.py). The stick then restarts into the new version; if
 * that one does not come up, the bootloader returns to the old one.
 */

/* Draws its own screen and takes over the button (app_input). */
void ota_update_start(void);
void ota_update_stop(void);

/* Version of the running firmware, e.g. "1.1". */
const char *ota_update_version(void);

/* Call once the firmware has come up (menu on screen): keeps a freshly
 * installed version. Without it the bootloader goes back to the old one
 * at the next start. */
void ota_update_confirm_running(void);

#ifdef __cplusplus
}
#endif

#endif // OTA_UPDATE_H
