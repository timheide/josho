#ifndef APP_INPUT_H
#define APP_INPUT_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Button input for a running app.
 *
 * While an app is active it can take over the button: a short press (click)
 * and a long press (hold) are delivered to the handlers it registers here,
 * instead of the menu's default "a long press leaves the app". The app
 * decides for itself what a press does (e.g. move a cursor, run a script)
 * and, when it wants to be closed, calls app_input_request_exit().
 *
 * All callbacks run in the button task. The menu (main.c) owns this module:
 * it dispatches the presses and clears the handlers when the app ends.
 */

typedef void (*app_input_cb)(void);

/* An app registers its handlers (either may be NULL). */
void app_input_set(app_input_cb on_click, app_input_cb on_hold);

/* Optional: called the moment the button goes down, before it is known
 * whether the press becomes a click or a hold. For actions that must not
 * wait, like stopping a running script. The click or hold of the same
 * press is still delivered afterwards. */
void app_input_set_press(app_input_cb on_press);

/* The menu clears the handlers when the app is left. */
void app_input_clear(void);

/* True while an app has handlers registered. */
bool app_input_active(void);

/* The menu calls these for presses while an app is active. */
void app_input_dispatch_press(void);
void app_input_dispatch_click(void);
void app_input_dispatch_hold(void);

/* An app's hold handler calls this to ask the menu to close the app. */
void app_input_request_exit(void);

/* The menu checks this after a hold and leaves the app when it is set. */
bool app_input_exit_requested(void);

#ifdef __cplusplus
}
#endif

#endif // APP_INPUT_H
