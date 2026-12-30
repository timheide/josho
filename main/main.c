#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "tft_display.h"
#include "wifi_usb_stick.h"
#include "wifi_repeater.h"
#include "rubber_ducky.h"
#include "usb_msc.h"
#include "usb_mtp.h"
#include "sd_card.h"
#include "wifi_manager.h"
#include "boot_anim.h"
#include "app_input.h"
#include "ota_update.h"

static const char *TAG = "Josho";

// Button and LED pins for T-Dongle-S3
#define BTN_PIN         0
#define LED_DI_PIN      40
#define LED_CI_PIN      39

/* Menu: the apps first, then a separator line, then the settings. The
 * separator is drawn only; the cursor never stops on it. */
/* Bottom-row wording, the same in every app: "Exit" leaves a running app
 * for this menu, "Back" leaves a screen that only shows a note or an error
 * (or goes one step back inside an app). */
#define MENU_ITEMS 11

static const char* menu_items[MENU_ITEMS] = {
    "USB Drive",
    "USB Drive (MTP)",
    "WiFi Files",
    "WiFi Repeater",
    "Rubber Ducky",
    "WiFi Setup",
    "Clear WiFi",
    "New Password",
    "Boot to App",
    "Update",
    "Info"
};

enum MenuItems {
    MENU_USB_MSC = 0,
    MENU_USB_MTP,
    MENU_WIFI_USB_STICK,
    MENU_WIFI_REPEATER,
    MENU_RUBBER_DUCKY,
    MENU_WIFI_SETUP,
    MENU_CLEAR_WIFI,
    MENU_NEW_PASSWORD,
    MENU_BOOT,
    MENU_UPDATE,
    MENU_ABOUT
};

#define MENU_SEPARATOR_BEFORE MENU_WIFI_SETUP

static int current_menu_item = 0;
static int menu_offset = 0;    /* first visible menu item */
static bool in_menu_item = false;
static bool button_pressed = false;
static bool long_press_detected = false;

// Menu drawing optimization variables
static int last_current_item = -1;
static int last_menu_offset = -1;

// Button debounce and timing
#define DEBOUNCE_DELAY_MS     50
#define LONG_PRESS_DELAY_MS   1000
/* A press up to this long is a click. Longer ones start the hold bar; a
 * hold that is let go before the bar is full does nothing. */
#define CLICK_MAX_MS          500

/* The backlight goes off after this time without a button press, in the
 * menu and inside every app. The press that switches it back on does
 * nothing else. */
#define DISPLAY_TIMEOUT_MS    60000
/* ... and after this time while an app asked to keep the display awake
 * (tft_display_keep_awake: hotspot password on screen, script running). */
#define DISPLAY_TIMEOUT_LONG_MS 300000

/* First boot: a short guide to the button, shown until the user confirms
 * "I understand" once. The choice itself is the exercise: a short press
 * moves to the other answer, a long press confirms it. */
#define INTRO_NVS_NS   "josho"
#define INTRO_NVS_KEY  "intro_done"

static bool in_intro = false;
static int intro_page = 0;     /* 0: short guide, 1: longer explanation */
static int intro_choice = 0;   /* 0: "I don't understand", 1: "I understand" */

/* Boot settings: which app starts by itself when the stick is plugged in.
 * Stored by a fixed key, not by menu position, so reordering the menu
 * does not change the setting. */
#define BOOT_NVS_KEY   "autostart"

static const struct {
    const char *label;
    const char *key;     /* "" = no app, show the menu */
    int menu;            /* menu item that is started */
} boot_options[] = {
    { "Menu (no app)",    "",         -1 },
    { "USB Drive",        "msc",      MENU_USB_MSC },
    { "USB Drive (MTP)",  "mtp",      MENU_USB_MTP },
    { "WiFi Files",       "stick",    MENU_WIFI_USB_STICK },
    { "WiFi Repeater",    "repeater", MENU_WIFI_REPEATER },
    { "Rubber Ducky",     "ducky",    MENU_RUBBER_DUCKY },
};
#define BOOT_OPTIONS (int)(sizeof(boot_options) / sizeof(boot_options[0]))

static int boot_choice = 0;    /* option selected on the Boot screen */

/* "Clear WiFi" and "New Password" ask first: Cancel is selected, a click
 * moves to the other answer. */
static bool clear_asking = false;
static int clear_choice = 0;   /* 0: "Cancel", 1: do it */
static char clear_ssid[33];

static uint32_t button_press_start = 0;
static uint32_t last_button_state_change = 0;
static bool last_button_state = true; // true = not pressed (pull-up)

// Function prototypes
void button_task(void *pvParameters);
static void led_off(void);
void handle_single_click(void);
void handle_long_press(void);
void navigate_menu(void);
void enter_menu_item(void);
void exit_menu_item(void);
void draw_menu(void);
static void menu_scroll_to_current(void);
static const char *boot_title(void);
static bool intro_needed(void);
static void intro_draw(void);
static void intro_draw_choices(void);
static void intro_confirm(void);
static void clear_wifi_open(void);
static void clear_wifi_draw_choices(void);
static void clear_wifi_run(void);
static void new_password_open(void);
static void new_password_draw_choices(void);
static void new_password_run(void);
static void info_draw(void);
static int boot_saved_option(void);
static void boot_draw(void);
static void boot_save(void);
static void autostart(void);

void app_main(void) {
    const char *boot = boot_title();
    ESP_LOGW(TAG, "boot reason: %s", boot);
    ESP_LOGI(TAG, "Josho starting...");
    
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    
    // Initialize TFT Display
    ESP_LOGI(TAG, "Initializing TFT Display...");
    tft_display_init();
    tft_display_set_font(TFT_FONT_5X8); /* compact; use TFT_FONT_5X8 for umlauts/€ */
    ESP_LOGI(TAG, "TFT Display initialized");

    // Backlight is handled in the display initialization

    /* Run at 80 MHz whenever all tasks are idle and at 240 MHz while there
     * is work. 80 MHz keeps the peripheral clock unchanged, so WiFi, USB,
     * the display and the SD card do not notice. No light sleep: the
     * hotspot and USB need the chip awake. */
    esp_pm_config_t pm = { .max_freq_mhz = 240, .min_freq_mhz = 80, .light_sleep_enable = false };
    esp_pm_configure(&pm);

    // Boot animation, then the menu
    boot_anim_play();

    // First boot: explain the button; afterwards the menu
    if (intro_needed()) {
        in_intro = true;
        intro_draw();
    } else {
        draw_menu();
    }

    // Initialize hardware
    ESP_LOGI(TAG, "Initializing GPIO...");
    
    // Configure button pin
    gpio_config_t btn_config = {
        .pin_bit_mask = (1ULL << BTN_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&btn_config);
    
    led_off();

    // Create tasks
    xTaskCreate(button_task, "button_task", 8192, NULL, 5, NULL);

    /* Display, menu and button are up: a version that was just installed
     * by "Update" may stay. */
    ota_update_confirm_running();

    ESP_LOGI(TAG, "System initialized. Use button to navigate menu.");
    
    // Main loop - just keep the tasks running
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static const char *boot_title(void)
{
    /* Normal starts (power on, flashing / USB reset, esp_restart) show the
     * name; only abnormal resets are reported in the title line. */
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
    case ESP_RST_USB:
    case ESP_RST_SW:
    case ESP_RST_EXT:
    case ESP_RST_DEEPSLEEP:
        return "Josho";
    case ESP_RST_PANIC:
        return "RST panic";
    case ESP_RST_INT_WDT:
        return "RST int wdt";
    case ESP_RST_TASK_WDT:
        return "RST task wdt";
    case ESP_RST_WDT:
        return "RST watchdog";
    case ESP_RST_BROWNOUT:
        return "RST brownout";
    default:
        return "RST other";
    }
}

void button_task(void *pvParameters) {
    /* A press that is still held across a reboot must not enter the first
     * menu item again, or a crash there would become a restart loop. */
    while (gpio_get_level(BTN_PIN) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    /* Started here and not in app_main, so the app runs in the same task
     * as every later button action */
    if (!in_intro)
        autostart();

    uint32_t last_activity = xTaskGetTickCount() * portTICK_PERIOD_MS;
    bool wake_press = false;

    while (1) {
        bool current_state = gpio_get_level(BTN_PIN) == 0; // Active low
        uint32_t current_time = xTaskGetTickCount() * portTICK_PERIOD_MS;
        
        // Debounce logic
        if (current_state != last_button_state) {
            if (current_time - last_button_state_change >= DEBOUNCE_DELAY_MS) {
                last_button_state = current_state;
                last_button_state_change = current_time;
                
                last_activity = current_time;
                if (current_state) {
                    // Button pressed
                    button_press_start = current_time;
                    button_pressed = true;
                    long_press_detected = false;
                    if (!tft_display_backlight_is_on()) {
                        tft_display_backlight(true);
                        wake_press = true; /* this press only wakes the display */
                    } else if (in_menu_item) {
                        app_input_dispatch_press();
                    }
                } else {
                    // Button released
                    uint32_t press_duration = current_time - button_press_start;
                    
                    if (wake_press) {
                        wake_press = false;
                    } else if (!long_press_detected && press_duration < CLICK_MAX_MS) {
                        handle_single_click();
                    }
                    
                    if (!long_press_detected)
                        tft_ui_hold_bar(0);
                    button_pressed = false;
                    long_press_detected = false;
                }
            }
        }
        
        // Check for long press
        if (button_pressed && !long_press_detected && !wake_press) {
            uint32_t press_duration = current_time - button_press_start;
            if (press_duration >= LONG_PRESS_DELAY_MS) {
                long_press_detected = true;
                tft_ui_hold_bar(TFT_WIDTH);
                handle_long_press();
                /* The new screen has its own plain line; forget the bar */
                tft_ui_hold_bar(0);
            } else if (press_duration >= CLICK_MAX_MS) {
                /* fills from empty to full between the click limit and the long press */
                tft_ui_hold_bar(1 + (TFT_WIDTH - 1) * (press_duration - CLICK_MAX_MS) /
                                    (LONG_PRESS_DELAY_MS - CLICK_MAX_MS));
            }
        }
        
        /* An app that was started just now may have kept this task busy
         * for a while (WiFi connect); count the timeout from its end. */
        if (button_pressed)
            last_activity = xTaskGetTickCount() * portTICK_PERIOD_MS;
        const uint32_t timeout = tft_display_keep_awake_get() ? DISPLAY_TIMEOUT_LONG_MS
                                                              : DISPLAY_TIMEOUT_MS;
        if (tft_display_backlight_is_on() &&
            xTaskGetTickCount() * portTICK_PERIOD_MS - last_activity >= timeout)
            tft_display_backlight(false);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* The RGB LED (APA102) is not used. Send it one "off" frame: its pins
 * float otherwise and it can light up at random. */
static void led_send_byte(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(LED_DI_PIN, (b >> i) & 1);
        gpio_set_level(LED_CI_PIN, 1);
        gpio_set_level(LED_CI_PIN, 0);
    }
}

static void led_off(void)
{
    gpio_config_t led_config = {
        .pin_bit_mask = (1ULL << LED_DI_PIN) | (1ULL << LED_CI_PIN),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&led_config);
    gpio_set_level(LED_CI_PIN, 0);
    static const uint8_t frame[] = {
        0x00, 0x00, 0x00, 0x00,   /* start */
        0xE0, 0x00, 0x00, 0x00,   /* brightness 0, black */
        0xFF, 0xFF, 0xFF, 0xFF,   /* end */
    };
    for (size_t i = 0; i < sizeof(frame); i++)
        led_send_byte(frame[i]);
}

void handle_single_click(void) {
    ESP_LOGI(TAG, "Single click detected");
    
    if (in_intro) {
        intro_choice ^= 1;
        intro_draw_choices();
    } else if (!in_menu_item) {
        navigate_menu();
    } else if (current_menu_item == MENU_BOOT) {
        boot_choice = (boot_choice + 1) % BOOT_OPTIONS;
        boot_draw();
    } else if (current_menu_item == MENU_CLEAR_WIFI) {
        if (clear_asking) {
            clear_choice ^= 1;
            clear_wifi_draw_choices();
        }
    } else if (current_menu_item == MENU_NEW_PASSWORD) {
        if (clear_asking) {
            clear_choice ^= 1;
            new_password_draw_choices();
        }
    } else if (app_input_active()) {
        /* An app that handles the button itself (e.g. Rubber Ducky) */
        app_input_dispatch_click();
    }
    /* Otherwise a click inside an app does nothing: the only action is the
     * one in the bottom row, and a long press runs it. */
}

void handle_long_press(void) {
    ESP_LOGI(TAG, "Long press detected");
    
    if (in_intro) {
        intro_confirm();
    } else if (in_menu_item) {
        if (current_menu_item == MENU_BOOT) {
            boot_save();
            exit_menu_item();
        } else if (current_menu_item == MENU_CLEAR_WIFI && clear_asking && clear_choice == 1) {
            clear_wifi_run();   /* shows the result; the next hold leaves */
        } else if (current_menu_item == MENU_NEW_PASSWORD && clear_asking && clear_choice == 1) {
            new_password_run();
        } else if (app_input_active()) {
            /* The app decides: move within its own menu, or ask to be left */
            app_input_dispatch_hold();
            if (app_input_exit_requested())
                exit_menu_item();
        } else {
            exit_menu_item();
        }
    } else {
        enter_menu_item();
    }
}

void navigate_menu(void) {
    current_menu_item = (current_menu_item + 1) % MENU_ITEMS;
    menu_scroll_to_current();
    draw_menu();
}

void enter_menu_item(void) {
    in_menu_item = true;
    
    ESP_LOGI(TAG, "Entering menu item: %d", current_menu_item);
    
    switch (current_menu_item) {
        case MENU_USB_MSC:
            {
                tft_ui_title("USB Drive");
                tft_display_println("Starting...", THEME_WARN);
                esp_err_t msc_ret = usb_msc_init();
                tft_ui_title("USB Drive");
                if (msc_ret == ESP_OK) {
                    tft_display_println("SD card exposed", THEME_INFO);
                    tft_display_println("via USB", THEME_INFO);
                    uint64_t mb = usb_msc_card_size_mb();
                    if (mb > 0) {
                        char size_line[32];
                        if (mb >= 1024) {
                            snprintf(size_line, sizeof(size_line), "Size: %.1f GB", mb / 1024.0);
                        } else {
                            snprintf(size_line, sizeof(size_line), "Size: %llu MB", mb);
                        }
                        tft_display_println(size_line, THEME_INFO);
                    }
                    /* The host mounts the card itself; just show what is on it. */
                    const sd_layout_t *layout = sd_card_get_layout();
                    if (layout && layout->count > 0) {
                        char fs_line[32];
                        snprintf(fs_line, sizeof(fs_line), "%s %s",
                                 sd_fs_name(layout->vol[0].fs), sd_table_name(layout->table));
                        tft_display_println(fs_line, THEME_INFO);
                    }
                } else if (msc_ret == ESP_ERR_NOT_FOUND) {
                    tft_display_println("No SD card", THEME_ERR);
                    tft_display_println("Insert one, try again", THEME_TEXT);
                } else {
                    tft_display_println("USB start failed", THEME_ERR);
                }
                tft_display_println("", THEME_TEXT);
                tft_ui_action(msc_ret == ESP_OK ? "Exit" : "Back");
            }
            break;

        case MENU_USB_MTP:
            {
                tft_ui_title("USB Drive (MTP)");
                tft_display_println("Starting...", THEME_WARN);
                esp_err_t mtp_ret = usb_mtp_init();
                tft_ui_title("USB Drive (MTP)");
                if (mtp_ret == ESP_OK) {
                    tft_display_println("SD card shared", THEME_INFO);
                    tft_display_println("via MTP", THEME_INFO);
                } else {
                    tft_display_println("Failed to start!", THEME_ERR);
                }
                {
                    char st[24];
                    tft_display_println(sd_card_status_text(st, sizeof(st)),
                                        mtp_ret == ESP_OK ? THEME_INFO : THEME_WARN);
                }
                tft_display_println("", THEME_TEXT);
                tft_ui_action(mtp_ret == ESP_OK ? "Exit" : "Back");
            }
            break;

        case MENU_WIFI_USB_STICK:
            tft_ui_title("WiFi Files");
            tft_display_println("Starting...", THEME_WARN);

            // Initialize WiFi Files (draws its own status or error screen)
            wifi_usb_stick_init();
            break;
            
        case MENU_WIFI_REPEATER:
            // Initialize WiFi Repeater (shows its own error, e.g. no saved WiFi)
            wifi_repeater_init();
            break;
            
        case MENU_UPDATE:
            ota_update_start();   /* draws its own screens */
            break;

        case MENU_ABOUT:
            info_draw();
            break;
            
        case MENU_WIFI_SETUP:
            if (wifi_setup_start() != ESP_OK) {
                tft_ui_action("Back");
            }
            break;

        case MENU_CLEAR_WIFI:
            clear_wifi_open();
            break;

        case MENU_NEW_PASSWORD:
            new_password_open();
            break;

        case MENU_BOOT:
            boot_choice = boot_saved_option();
            boot_draw();
            break;

        case MENU_RUBBER_DUCKY:
            {
                esp_err_t rd_ret = rubber_ducky_init();
                if (rd_ret != ESP_OK) {
                    tft_ui_title("Rubber Ducky");
                    tft_display_println("Failed to start!", THEME_ERR);
                    tft_display_println("", THEME_TEXT);
                    tft_ui_action("Back");
                }
            }
            break;
    }
}

void exit_menu_item(void) {
    ESP_LOGI(TAG, "Exiting menu item");
    
    // Clean up based on which menu item was active
    switch (current_menu_item) {
        case MENU_USB_MSC:
            if (usb_msc_is_running()) {
                ESP_LOGI(TAG, "Ejecting USB Mass Storage...");
                usb_msc_deinit();
            }
            break;
        case MENU_USB_MTP:
            if (usb_mtp_is_running()) {
                ESP_LOGI(TAG, "Stopping USB MTP...");
                usb_mtp_deinit();
            }
            break;
        case MENU_WIFI_USB_STICK:
            ESP_LOGI(TAG, "Cleaning up WiFi USB Stick...");
            wifi_usb_stick_deinit();
            break;
        case MENU_WIFI_REPEATER:
            if (wifi_repeater_is_running()) {
                ESP_LOGI(TAG, "Cleaning up WiFi Repeater...");
                wifi_repeater_deinit();
            }
            break;
        case MENU_WIFI_SETUP:
            wifi_setup_stop();
            break;
        case MENU_UPDATE:
            ota_update_stop();
            break;
        case MENU_RUBBER_DUCKY:
            if (rubber_ducky_is_running()) {
                ESP_LOGI(TAG, "Cleaning up Rubber Ducky...");
                rubber_ducky_deinit();
            }
            break;
        default:
            break;
    }
    
    app_input_clear();
    clear_asking = false;
    if (current_menu_item == MENU_NEW_PASSWORD)
        tft_display_keep_awake(false);
    in_menu_item = false;

    // The app drew over the whole screen: clear it and redraw every line
    // (draw_menu otherwise only repaints the lines that changed).
    last_current_item = -1;
    draw_menu();
}

/* Menu layout: title + accent line, then the rows and the separator gap,
 * a scrollbar on the right. Scrolling moves by whole rows; rows that do
 * not fit completely are not drawn. Only changed rows are repainted while
 * the view does not scroll. */
#define MENU_TOP      (2 + 8 + 4)        /* first row below title and line */
#define MENU_ROW_H    8
#define MENU_SEP_H    5                  /* gap with the separator line */
#define MENU_VIEW_H   (TFT_HEIGHT - MENU_TOP)
#define MENU_BAR_X    (TFT_WIDTH - 3)

/* Position of an item in the whole (unscrolled) list */
static int menu_item_y(int i)
{
    return i * MENU_ROW_H + (i >= MENU_SEPARATOR_BEFORE ? MENU_SEP_H : 0);
}

static bool menu_item_fits(int i, int offset)
{
    return menu_item_y(i) + MENU_ROW_H - menu_item_y(offset) <= MENU_VIEW_H;
}

static int menu_offset_for(int item)
{
    int offset = item < menu_offset ? item : menu_offset;
    if (item == 0)
        offset = 0;
    while (!menu_item_fits(item, offset))
        offset++;
    return offset;
}

static void menu_scroll_to_current(void)
{
    menu_offset = menu_offset_for(current_menu_item);
}

static void draw_menu_row(int menu_index)
{
    const uint16_t y = MENU_TOP + menu_item_y(menu_index) - menu_item_y(menu_offset);
    const bool sel = (menu_index == current_menu_item);
    const uint16_t bg = sel ? THEME_SELECT : THEME_BG;
    const uint16_t fg = sel ? THEME_TEXT : THEME_MUTED;

    tft_fill_rect(0, y, MENU_BAR_X - 1, MENU_ROW_H, bg);
    if (sel) {
        tft_fill_rect(0, y, 2, MENU_ROW_H, THEME_ACCENT);   /* neon edge */
    }
    tft_display_set_text_color(fg, bg);
    tft_display_set_cursor(6, y);
    tft_display_print(menu_items[menu_index], fg);
}

static void draw_menu_separator(void)
{
    if (menu_offset >= MENU_SEPARATOR_BEFORE ||
        !menu_item_fits(MENU_SEPARATOR_BEFORE - 1, menu_offset))
        return;
    const int y = MENU_TOP + menu_item_y(MENU_SEPARATOR_BEFORE) - MENU_SEP_H
                - menu_item_y(menu_offset);
    tft_draw_fast_hline(6, y + MENU_SEP_H / 2, MENU_BAR_X - 10, THEME_SELECT);
}

static void draw_menu_scrollbar(void)
{
    const int total = menu_item_y(MENU_ITEMS);
    const int max_scroll = menu_item_y(menu_offset_for(MENU_ITEMS - 1));
    tft_fill_rect(MENU_BAR_X, MENU_TOP, 2, MENU_VIEW_H, THEME_SURFACE);
    const uint16_t thumb_h = MENU_VIEW_H * MENU_VIEW_H / total;
    const uint16_t thumb_y = MENU_TOP + (max_scroll > 0
        ? (MENU_VIEW_H - thumb_h) * menu_item_y(menu_offset) / max_scroll : 0);
    tft_fill_rect(MENU_BAR_X, thumb_y, 2, thumb_h, THEME_ACCENT);
}

void draw_menu(void) {
    const bool full = (last_current_item == -1 || last_menu_offset != menu_offset);

    if (full) {
        /* Title: the device name, or the reason of an abnormal reset */
        const char *title = boot_title();
        tft_ui_title(title);
        if (title[0] != 'J') {
            tft_display_set_text_color(THEME_WARN, THEME_BG);
            tft_display_set_cursor(4, 2);
            tft_display_print(title, THEME_WARN);
        }
        if (menu_item_y(MENU_ITEMS) > MENU_VIEW_H) {
            draw_menu_scrollbar();
        }
        draw_menu_separator();
    }

    for (int i = menu_offset; i < MENU_ITEMS && menu_item_fits(i, menu_offset); i++) {
        if (full || i == current_menu_item || i == last_current_item) {
            draw_menu_row(i);
        }
    }

    last_current_item = current_menu_item;
    last_menu_offset = menu_offset;
}

/* ---- First-boot guide ---------------------------------------------- */

#define INTRO_TEXT_Y    16
#define INTRO_TEXT_H    9
#define INTRO_CHOICE_Y  46
#define INTRO_CHOICE_H  10

static bool intro_needed(void)
{
    nvs_handle_t h;
    uint8_t done = 0;
    if (nvs_open(INTRO_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, INTRO_NVS_KEY, &done);
        nvs_close(h);
    }
    return !done;
}

static void intro_save_done(void)
{
    nvs_handle_t h;
    if (nvs_open(INTRO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, INTRO_NVS_KEY, 1);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void intro_line(int n, const char *key, const char *text)
{
    const uint16_t y = INTRO_TEXT_Y + n * INTRO_TEXT_H;
    tft_display_set_text_color(THEME_INFO, THEME_BG);
    tft_display_set_cursor(4, y);
    tft_display_print(key, THEME_INFO);
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
    tft_display_print(text, THEME_TEXT);
}

/* Two answers below each other; the selected one looks like a selected
 * menu item. A click moves, a long press confirms. */
static void draw_two_choices(const char *const labels[2], int selected)
{
    for (int i = 0; i < 2; i++) {
        const uint16_t y = INTRO_CHOICE_Y + i * INTRO_CHOICE_H;
        const bool sel = (i == selected);
        const uint16_t bg = sel ? THEME_SELECT : THEME_BG;
        const uint16_t fg = sel ? THEME_TEXT : THEME_MUTED;
        tft_fill_rect(0, y, TFT_WIDTH, INTRO_CHOICE_H, bg);
        if (sel)
            tft_fill_rect(0, y, 2, INTRO_CHOICE_H, THEME_ACCENT);
        tft_display_set_text_color(fg, bg);
        tft_display_set_cursor(6, y + 1);
        tft_display_print(labels[i], fg);
    }
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
}

static void intro_draw_choices(void)
{
    static const char *const labels[2] = { "I don't understand", "I understand" };
    draw_two_choices(labels, intro_choice);
}

static void intro_draw(void)
{
    if (intro_page == 0) {
        tft_ui_title("Welcome to Josho");
        intro_line(0, "Short press: ", "navigate");
        intro_line(1, "Long press:  ", "confirm");
    } else {
        tft_ui_title("How it works");
        intro_line(0, "Tap ", "to go to the next");
        intro_line(1, "Hold ", "until the bar is full");
        intro_line(2, "Leave an app: ", "hold on Exit");
    }
    intro_draw_choices();
    tft_ui_hint("Hold until the bar is full");
}

static void intro_confirm(void)
{
    if (intro_choice == 0) {
        /* Explain in more words and let the user try again */
        intro_page = 1;
        intro_draw();
        return;
    }
    intro_save_done();
    in_intro = false;
    last_current_item = -1;
    draw_menu();
}

/* ---- Clear WiFi / Info ------------------------------------------------ */

/* One display line holds 26 characters; longer text ends in "..". */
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

static void clear_wifi_draw_choices(void)
{
    static const char *const labels[2] = { "Cancel", "Clear WiFi" };
    draw_two_choices(labels, clear_choice);
}

static void clear_wifi_open(void)
{
    tft_ui_title("Clear WiFi");
    clear_choice = 0;
    clear_asking = wifi_mgr_get_saved_ssid(clear_ssid, sizeof(clear_ssid)) == ESP_OK;
    if (!clear_asking) {
        tft_display_println("No WiFi saved", THEME_OK);
        tft_ui_action("Back");
        return;
    }
    tft_display_println("Forget this WiFi?", THEME_TEXT);
    println_fit(clear_ssid, THEME_INFO);
    clear_wifi_draw_choices();
    tft_ui_hint("Click=next  Hold=select");
}

static void clear_wifi_run(void)
{
    clear_asking = false;
    tft_ui_title("Clear WiFi");
    if (wifi_mgr_clear_credentials() == ESP_OK) {
        tft_display_println("Removed:", THEME_OK);
        println_fit(clear_ssid, THEME_OK);
        tft_display_println("", THEME_TEXT);
        tft_display_println("Apps now use the", THEME_WARN);
        tft_display_println("Josho hotspot", THEME_WARN);
    } else {
        tft_display_println("Could not clear!", THEME_ERR);
    }
    tft_ui_action("Back");
}

/* A new random password for the hotspot and the web login. */
static void new_password_draw_choices(void)
{
    static const char *const labels[2] = { "Cancel", "New password" };
    draw_two_choices(labels, clear_choice);
}

static void new_password_open(void)
{
    char ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1], line[32];
    wifi_mgr_get_hotspot(ap_ssid, ap_pass);

    tft_ui_title("New Password");
    tft_display_println("Hotspot + web login", THEME_TEXT);
    snprintf(line, sizeof(line), "Now: %s", ap_pass);
    tft_display_println(line, THEME_INFO);
    clear_choice = 0;
    clear_asking = true;
    new_password_draw_choices();
    tft_ui_hint("Click=next  Hold=select");
}

static void new_password_run(void)
{
    char ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1], line[32];
    clear_asking = false;
    const esp_err_t e = wifi_mgr_new_hotspot_password();
    wifi_mgr_get_hotspot(ap_ssid, ap_pass);

    tft_ui_title("New Password");
    if (e == ESP_OK) {
        tft_display_println("New password:", THEME_OK);
        snprintf(line, sizeof(line), "PW: %s", ap_pass);
        tft_display_println(line, THEME_INFO);
        tft_display_println("", THEME_TEXT);
        tft_display_println("Reconnect your devices", THEME_WARN);
        tft_display_println("to the Josho hotspot", THEME_WARN);
        tft_display_keep_awake(true);   /* time to write it down */
    } else {
        tft_display_println("Could not save!", THEME_ERR);
        snprintf(line, sizeof(line), "PW: %s", ap_pass);
        tft_display_println(line, THEME_INFO);
    }
    tft_ui_action("Back");
}

/* What a user looks for: which WiFi is saved, and the hotspot / web login. */
static void info_draw(void)
{
    char ssid[33], ap_ssid[33], ap_pass[WIFI_MGR_AP_PASS_LEN + 1], line[48];

    tft_ui_title("Info");
    snprintf(line, sizeof(line), "Josho %s", ota_update_version());
    tft_display_println(line, THEME_TEXT);
    if (wifi_mgr_get_saved_ssid(ssid, sizeof(ssid)) == ESP_OK)
        snprintf(line, sizeof(line), "WiFi: %s", ssid);
    else
        snprintf(line, sizeof(line), "WiFi: none saved");
    println_fit(line, THEME_INFO);
    wifi_mgr_get_hotspot(ap_ssid, ap_pass);
    snprintf(line, sizeof(line), "Hotspot: %s", ap_ssid);
    tft_display_println(line, THEME_INFO);
    snprintf(line, sizeof(line), "PW: %s", ap_pass);
    tft_display_println(line, THEME_INFO);
    tft_display_println("Web login: " WIFI_MGR_WEB_USER " + PW", THEME_TEXT);
    tft_ui_action("Back");
}

/* ---- Boot settings --------------------------------------------------- */

#define BOOT_LIST_Y  (2 + 8 + 4 + 9)   /* below the "Start on plug-in:" line */
#define BOOT_ROW_H   8

static int boot_saved_option(void)
{
    char key[16] = "";
    size_t len = sizeof(key);
    nvs_handle_t h;
    if (nvs_open(INTRO_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, BOOT_NVS_KEY, key, &len) != ESP_OK)
            key[0] = 0;
        nvs_close(h);
    }
    for (int i = 0; i < BOOT_OPTIONS; i++)
        if (strcmp(key, boot_options[i].key) == 0)
            return i;
    return 0;
}

static void boot_save(void)
{
    nvs_handle_t h;
    if (nvs_open(INTRO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, BOOT_NVS_KEY, boot_options[boot_choice].key);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void boot_draw(void)
{
    tft_ui_title("Boot to App");
    tft_display_set_text_color(THEME_MUTED, THEME_BG);
    tft_display_set_cursor(4, 2 + 8 + 4);
    tft_display_print("Start on plug-in:", THEME_MUTED);
    for (int i = 0; i < BOOT_OPTIONS; i++) {
        const uint16_t y = BOOT_LIST_Y + i * BOOT_ROW_H;
        const bool sel = (i == boot_choice);
        const uint16_t bg = sel ? THEME_SELECT : THEME_BG;
        const uint16_t fg = sel ? THEME_TEXT : THEME_MUTED;
        tft_fill_rect(0, y, TFT_WIDTH, BOOT_ROW_H, bg);
        if (sel)
            tft_fill_rect(0, y, 2, BOOT_ROW_H, THEME_ACCENT);
        tft_display_set_text_color(fg, bg);
        tft_display_set_cursor(6, y);
        tft_display_print(boot_options[i].label, fg);
    }
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
    tft_ui_hint("Hold = save & exit");
}

/* Start the chosen app after a normal power-on. After a crash or watchdog
 * reset the menu comes up instead, so a failing app cannot turn into a
 * restart loop. */
static void autostart(void)
{
    const int opt = boot_saved_option();
    if (opt == 0 || boot_title()[0] != 'J')
        return;
    current_menu_item = boot_options[opt].menu;
    menu_scroll_to_current();
    enter_menu_item();
}
