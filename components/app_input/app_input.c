#include "app_input.h"
#include <stddef.h>

static app_input_cb s_on_click;
static app_input_cb s_on_hold;
static app_input_cb s_on_press;
static bool s_exit;

void app_input_set(app_input_cb on_click, app_input_cb on_hold)
{
    s_on_click = on_click;
    s_on_hold = on_hold;
    s_exit = false;
}

void app_input_set_press(app_input_cb on_press)
{
    s_on_press = on_press;
}

void app_input_clear(void)
{
    s_on_click = NULL;
    s_on_hold = NULL;
    s_on_press = NULL;
    s_exit = false;
}

bool app_input_active(void)
{
    return s_on_click || s_on_hold;
}

void app_input_dispatch_press(void)
{
    if (s_on_press)
        s_on_press();
}

void app_input_dispatch_click(void)
{
    if (s_on_click)
        s_on_click();
}

void app_input_dispatch_hold(void)
{
    if (s_on_hold)
        s_on_hold();
}

void app_input_request_exit(void)
{
    s_exit = true;
}

bool app_input_exit_requested(void)
{
    return s_exit;
}
