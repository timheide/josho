#ifndef TFT_DISPLAY_H
#define TFT_DISPLAY_H

#include <stdint.h>
#include <stdbool.h>
#include "driver/spi_master.h"
#include "driver/gpio.h"

// Pin definitions for T-Dongle-S3
#define TFT_MISO    GPIO_NUM_8
#define TFT_MOSI    GPIO_NUM_3
#define TFT_SCLK    GPIO_NUM_5
#define TFT_CS      GPIO_NUM_4
#define TFT_DC      GPIO_NUM_2
#define TFT_RST     GPIO_NUM_1
#define TFT_BL      GPIO_NUM_38  /* backlight, active low */

// Display dimensions (landscape mode)
#define TFT_WIDTH   160
#define TFT_HEIGHT  80

// ST7735 offsets for T-Dongle-S3
#define ST7735_COLSTART 26
#define ST7735_ROWSTART 1

/** Text font: driver default is 5×5; app may call `tft_display_set_font` after init. Use `tft_display_line_height()` for layout. */
typedef enum {
    TFT_FONT_5X8 = 0,
    TFT_FONT_5X5 = 1,
} tft_font_t;

// Color definitions (RGB565 format) - TFT_eSPI compatible
#define TFT_BLACK       0x0000
#define TFT_NAVY        0x000F
#define TFT_DARKGREEN   0x03E0
#define TFT_DARKCYAN    0x03EF
#define TFT_MAROON      0x7800
#define TFT_PURPLE      0x780F
#define TFT_OLIVE       0x7BE0
#define TFT_LIGHTGREY   0xC618
#define TFT_DARKGREY    0x7BEF
#define TFT_BLUE        0x001F
#define TFT_GREEN       0x07E0
#define TFT_CYAN        0x07FF
#define TFT_RED         0xF800
#define TFT_MAGENTA     0xF81F
#define TFT_YELLOW      0xFFE0
#define TFT_WHITE       0xFFFF
#define TFT_ORANGE      0xFD20
#define TFT_GREENYELLOW 0xAFE5
#define TFT_PINK        0xF81F
#define TFT_BROWN       0x9A60
#define TFT_GOLD        0xFEA0
#define TFT_SILVER      0xC618
#define TFT_SKYBLUE     0x867D
#define TFT_VIOLET      0x915C

// Function prototypes
/* Josho theme (synthwave palette, matches the boot animation). Use these
 * instead of raw colours so all screens look the same. */
#define THEME_BG       0x0843  /* #0E0A1F background */
#define THEME_SURFACE  0x20A8  /* #241540 bars, tracks */
#define THEME_SELECT   0x78F3  /* #7A1E9E selected menu item */
#define THEME_TITLE    0x7F5F  /* #7FE8FF screen titles */
#define THEME_ACCENT   0xF95A  /* #FF2BD6 neon magenta lines */
#define THEME_TEXT     0xE71F  /* #E6E0FF normal text */
#define THEME_MUTED    0x8C37  /* #8F84B8 inactive items */
#define THEME_INFO     0x3EBF  /* #3FD7FF addresses, values */
#define THEME_OK       0x5FF6  /* #5CFFB0 success */
#define THEME_WARN     0xFE0B  /* #FFC35C warnings */
#define THEME_ERR      0xFA6D  /* #FF4F6E errors */
#define THEME_HINT     0xB45C  /* #B48AE6 button hints */

void tft_display_init(void);
void tft_display_clear(uint16_t color);
void tft_display_draw_pixel(uint16_t x, uint16_t y, uint16_t color);
void tft_display_set_cursor(uint16_t x, uint16_t y);
void tft_display_set_font(tft_font_t font);
/** One line of text in pixels: glyph height × current `tft_display_set_text_size` (5 or 8 for built-in fonts). */
uint16_t tft_display_line_height(void);
/** One character column advance in pixels (6 for both fonts at scale 1). */
uint16_t tft_display_char_cell_width(void);
void tft_display_print(const char* text, uint16_t color);
void tft_display_println(const char* text, uint16_t color);
void tft_display_set_text_color(uint16_t color, uint16_t bg_color);
void tft_display_set_text_size(uint8_t size);
void tft_display_printf(uint16_t color, const char* format, ...);
void tft_display_draw_char(char c, uint16_t x, uint16_t y, uint16_t color);
void tft_display_set_rotation(uint8_t rotation);
void tft_display_test(void);
/* Full-screen frame, RGB565 big endian, DMA capable buffer of TFT_WIDTH*TFT_HEIGHT */
void tft_display_push_frame(const uint16_t *fb);

/* Screen building blocks: themed background, title with accent line (text
 * below starts at a 4 px margin), and a button hint in the bottom line. */
void tft_ui_title(const char *title);
void tft_ui_hint(const char *text);
/* Bottom row of an app screen: the selected action (e.g. "Exit") that a
 * long press runs. */
void tft_ui_action(const char *label);
/* Long-press progress bar on the line under the title: 1..TFT_WIDTH
 * filled pixels, 0 restores the plain line. */
void tft_ui_hold_bar(uint16_t width);

/* Backlight. Off saves the largest part of the display's power; the panel
 * keeps its content and can still be drawn to, so a screen that was
 * updated in the dark is current when the light comes back. */
void tft_display_backlight(bool on);
bool tft_display_backlight_is_on(void);

/* An app sets this while the screen shows something the user has to read
 * for longer (hotspot password, a running script): the menu then waits
 * much longer before it switches the backlight off. */
void tft_display_keep_awake(bool on);
bool tft_display_keep_awake_get(void);

// Drawing utilities
void tft_draw_fast_hline(uint16_t x, uint16_t y, uint16_t w, uint16_t color);
void tft_draw_fast_vline(uint16_t x, uint16_t y, uint16_t h, uint16_t color);
void tft_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void tft_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void tft_draw_line(int x0, int y0, int x1, int y1, uint16_t color);

// Menu system functions moved to main.c

#endif // TFT_DISPLAY_H 