#include "tft_display.h"
#include "font5x8.h"
#include "font5x5.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

static const char* TAG = "TFT_DISPLAY";

// Global variables for text rendering
static uint16_t cursor_x = 0;
static uint16_t cursor_y = 0;
static uint16_t text_color = TFT_WHITE;
static uint16_t text_bg_color = THEME_BG;
static uint16_t left_margin = 0;   /* where println and wrapping start a line */
static uint8_t text_size = 1;
static tft_font_t s_font = TFT_FONT_5X5;

static const uint8_t font5x5_blank[5] = {0, 0, 0, 0, 0};

// SPI handle
static spi_device_handle_t spi;

/* Apps draw from their own tasks while the button task draws the hold bar
 * and the menu. Every drawing primitive sets a window and then streams
 * pixels; the lock keeps two of them from mixing on the bus. Recursive,
 * because some primitives call others. */
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
#define LOCK()   do { if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); } while (0)
#define UNLOCK() do { if (s_lock) xSemaphoreGiveRecursive(s_lock); } while (0)

// ST7735 commands
#define ST7735_SWRESET  0x01
#define ST7735_SLPOUT   0x11
#define ST7735_DISPON   0x29
#define ST7735_CASET    0x2A
#define ST7735_RASET    0x2B
#define ST7735_RAMWR    0x2C
#define ST7735_MADCTL   0x36
#define ST7735_COLMOD   0x3A
#define ST7735_FRMCTR1  0xB1
#define ST7735_FRMCTR2  0xB2
#define ST7735_FRMCTR3  0xB3
#define ST7735_PWCTR1   0xC0
#define ST7735_PWCTR2   0xC1
#define ST7735_PWCTR3   0xC2
#define ST7735_PWCTR4   0xC3
#define ST7735_PWCTR5   0xC4
#define ST7735_VMCTR1   0xC5
#define ST7735_INVON    0x21

// Removed menu definitions - these belong in main.c

// Display offsets for GREENTAB160x80
#define ST7735_COLSTART 26
#define ST7735_ROWSTART 1

// Clean abstraction macros
#define TFT_X_OFFSET ST7735_ROWSTART
#define TFT_Y_OFFSET ST7735_COLSTART

#define X_TO_LCD(x) (x + TFT_X_OFFSET)
#define Y_TO_LCD(y) (y + TFT_Y_OFFSET)

static void _tft_spi_write_command(uint8_t cmd) {
    gpio_set_level(TFT_DC, 0);  // Command mode
    spi_transaction_t trans = {
        .length = 8,
        .tx_buffer = &cmd,
    };
    spi_device_transmit(spi, &trans);
}

static void _tft_spi_write_data(uint8_t data) {
    gpio_set_level(TFT_DC, 1);  // Data mode
    spi_transaction_t trans = {
        .length = 8,
        .tx_buffer = &data,
    };
    spi_device_transmit(spi, &trans);
}

static void _tft_spi_write_word(uint16_t data) {
    gpio_set_level(TFT_DC, 1);  // Data mode
    uint8_t data_bytes[2] = {(data >> 8) & 0xFF, data & 0xFF};
    spi_transaction_t trans = {
        .length = 16,
        .tx_buffer = data_bytes,
    };
    spi_device_transmit(spi, &trans);
}

static void st7735_init_sequence(void) {
    ESP_LOGI(TAG, "Starting ST7735 initialization sequence");
    
    // Software reset
    _tft_spi_write_command(ST7735_SWRESET);
    vTaskDelay(pdMS_TO_TICKS(150));
    
    // Sleep out
    _tft_spi_write_command(ST7735_SLPOUT);
    vTaskDelay(pdMS_TO_TICKS(120));
    
    // Frame rate control
    _tft_spi_write_command(ST7735_FRMCTR1);
    _tft_spi_write_data(0x01);
    _tft_spi_write_data(0x2C);
    _tft_spi_write_data(0x2D);
    
    _tft_spi_write_command(ST7735_FRMCTR2);
    _tft_spi_write_data(0x01);
    _tft_spi_write_data(0x2C);
    _tft_spi_write_data(0x2D);
    
    _tft_spi_write_command(ST7735_FRMCTR3);
    _tft_spi_write_data(0x01);
    _tft_spi_write_data(0x2C);
    _tft_spi_write_data(0x2D);
    _tft_spi_write_data(0x01);
    _tft_spi_write_data(0x2C);
    _tft_spi_write_data(0x2D);
    
    // Power control
    _tft_spi_write_command(ST7735_PWCTR1);
    _tft_spi_write_data(0xA2);
    _tft_spi_write_data(0x02);
    _tft_spi_write_data(0x84);
    
    _tft_spi_write_command(ST7735_PWCTR2);
    _tft_spi_write_data(0xC5);
    
    _tft_spi_write_command(ST7735_PWCTR3);
    _tft_spi_write_data(0x0A);
    _tft_spi_write_data(0x00);
    
    _tft_spi_write_command(ST7735_PWCTR4);
    _tft_spi_write_data(0x8A);
    _tft_spi_write_data(0x2A);
    
    _tft_spi_write_command(ST7735_PWCTR5);
    _tft_spi_write_data(0x8A);
    _tft_spi_write_data(0xEE);
    
    // VCOM control
    _tft_spi_write_command(ST7735_VMCTR1);
    _tft_spi_write_data(0x0E);
    
    // Memory Access Control - Landscape mode (rotation 1)
    _tft_spi_write_command(ST7735_MADCTL);
    _tft_spi_write_data(0x60);  // Row address order, Column address order, Row/Column exchange
    
    // Color mode - 16-bit color
    _tft_spi_write_command(ST7735_COLMOD);
    _tft_spi_write_data(0x05);
    
    // Invert colors (required for many ST7735 displays including T-Dongle-S3)
    _tft_spi_write_command(ST7735_INVON);
    vTaskDelay(pdMS_TO_TICKS(10));
    
    /* DISPON follows in tft_display_init(), after the RAM is cleared */
    ESP_LOGI(TAG, "ST7735 initialization completed");
}

static bool s_backlight;

void tft_display_backlight(bool on)
{
    s_backlight = on;
    gpio_set_level(TFT_BL, on ? 0 : 1); /* active low */
}

bool tft_display_backlight_is_on(void)
{
    return s_backlight;
}

static volatile bool s_keep_awake;

void tft_display_keep_awake(bool on)
{
    s_keep_awake = on;
}

bool tft_display_keep_awake_get(void)
{
    return s_keep_awake;
}

void tft_display_init(void) {
    esp_err_t ret;

    s_lock = xSemaphoreCreateRecursiveMutexStatic(&s_lock_buf);
    
    // Configure SPI bus
    spi_bus_config_t buscfg = {
        .miso_io_num = TFT_MISO,
        .mosi_io_num = TFT_MOSI,
        .sclk_io_num = TFT_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    
    ret = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SPI bus");
        return;
    }
    
    // Configure SPI device
    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 50000000,  // 50 MHz
        .mode = 0,
        .spics_io_num = TFT_CS,
        .queue_size = 7,
    };
    
    ret = spi_bus_add_device(SPI2_HOST, &devcfg, &spi);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add SPI device");
        return;
    }
    
    /* Backlight off (active low) until the panel RAM holds a defined
     * image; otherwise the random power-on RAM content flashes up. */
    gpio_set_level(TFT_BL, 1);

    // Configure GPIO pins for DC, RST and the backlight
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << TFT_DC) | (1ULL << TFT_RST) | (1ULL << TFT_BL),
        .pull_down_en = 0,
        .pull_up_en = 0,
    };
    gpio_config(&io_conf);
    gpio_set_level(TFT_BL, 1);
    
    // Reset display
    gpio_set_level(TFT_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(TFT_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    
    // Initialize display
    st7735_init_sequence();

    /* Clear the RAM while the display is still off, then switch on */
    tft_display_clear(TFT_BLACK);
    _tft_spi_write_command(ST7735_DISPON);
    vTaskDelay(pdMS_TO_TICKS(20));
    tft_display_backlight(true);
    
    ESP_LOGI(TAG, "TFT display initialized successfully");
}

static void tft_display_clear_unlocked(uint16_t color);

void tft_display_clear(uint16_t color) {
    LOCK();
    tft_display_clear_unlocked(color);
    UNLOCK();
}

static void tft_display_clear_unlocked(uint16_t color) {
    ESP_LOGD(TAG, "Clearing display with color 0x%04X", color);
    
    // Set window to full screen - landscape mode with T-Dongle-S3 offsets
    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(0));  // Row start offset
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(TFT_WIDTH - 1));  // Row end
    
    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(0));  // Column start offset
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(TFT_HEIGHT - 1));  // Column end
    
    _tft_spi_write_command(ST7735_RAMWR);
    
    // Fill screen with color - optimized with larger chunks and DMA
    uint8_t color_bytes[2] = {(color >> 8) & 0xFF, color & 0xFF};
    const int pixels_per_chunk = 512; // Much larger chunks
    uint8_t chunk_buffer[pixels_per_chunk * 2];
    
    // Fill chunk buffer with color pattern
    for (int i = 0; i < pixels_per_chunk * 2; i += 2) {
        chunk_buffer[i] = color_bytes[0];
        chunk_buffer[i + 1] = color_bytes[1];
    }
    
    gpio_set_level(TFT_DC, 1);  // Data mode
    int total_pixels = TFT_WIDTH * TFT_HEIGHT;
    int full_chunks = total_pixels / pixels_per_chunk;
    int remaining_pixels = total_pixels % pixels_per_chunk;
    
    // Send full chunks with DMA
    for (int chunk = 0; chunk < full_chunks; chunk++) {
        spi_transaction_t trans = {
            .length = pixels_per_chunk * 16,
            .tx_buffer = chunk_buffer,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            return;
        }
    }
    
    // Send remaining pixels
    if (remaining_pixels > 0) {
        spi_transaction_t trans = {
            .length = remaining_pixels * 16,
            .tx_buffer = chunk_buffer,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            return;
        }
    }
    
    cursor_x = 0;
    cursor_y = 0;
    left_margin = 0;
    text_bg_color = color;

    ESP_LOGD(TAG, "Display cleared");
}

void tft_display_set_text_color(uint16_t color, uint16_t bg_color) {
    text_color = color;
    text_bg_color = bg_color;
}

void tft_display_set_text_size(uint8_t size) {
    text_size = (size > 0) ? size : 1;
}

void tft_display_set_font(tft_font_t font) {
    s_font = font;
}

uint16_t tft_display_line_height(void) {
    return (uint16_t)((s_font == TFT_FONT_5X5 ? FONT5X5_CELL_H : 8) * text_size);
}

uint16_t tft_display_char_cell_width(void) {
    return (uint16_t)((s_font == TFT_FONT_5X5 ? FONT5X5_CELL_W : 6) * text_size);
}

void tft_display_print(const char* text, uint16_t color) {
    if (!text) return;

    uint16_t char_width = tft_display_char_cell_width();
    uint16_t char_height = tft_display_line_height();
    
    while (*text) {
        uint8_t c = utf8_to_codepoint(&text);
        
        if (c == '\n') {
            cursor_x = 0;
            cursor_y += char_height;
        } else if (c == '\r') {
            cursor_x = 0;
        } else {
            // Check if character would go past right edge - wrap to next line
            if (cursor_x + char_width > TFT_WIDTH) {
                cursor_x = left_margin;
                cursor_y += char_height;
            }
            
            // Check if we're past the bottom of the screen - stop drawing
            if (cursor_y + char_height > TFT_HEIGHT) {
                return; // Stop drawing, screen is full
            }
            
            tft_display_draw_char(c, cursor_x, cursor_y, color);
            cursor_x += char_width;
        }
    }
}

void tft_display_println(const char* text, uint16_t color) {
    tft_display_print(text, color);
    cursor_x = left_margin;

    uint16_t char_height = tft_display_line_height();
    // Only advance Y if there's room for another line
    if (cursor_y + char_height <= TFT_HEIGHT) {
        cursor_y += char_height;
    }
}

void tft_display_printf(uint16_t color, const char* format, ...) {
    // First, get the required buffer size
    va_list args;
    va_start(args, format);
    int size = vsnprintf(NULL, 0, format, args);
    va_end(args);
    
    if (size <= 0) return;
    
    // Allocate buffer with required size + safety margin
    char* buffer = heap_caps_malloc(size + 1, MALLOC_CAP_INTERNAL);
    if (!buffer) {
        ESP_LOGE(TAG, "Failed to allocate buffer for printf");
        return;
    }
    
    // Format the string
    va_start(args, format);
    vsnprintf(buffer, size + 1, format, args);
    va_end(args);
    
    // Print and free
    tft_display_print(buffer, color);
    free(buffer);
}

// Removed tft_display_draw_menu - menu logic moved to main.c

// Add a simple test function
void tft_display_test(void) {
    ESP_LOGI(TAG, "Testing display with simple patterns");
    
    // Test 1: Fill screen with different colors
    ESP_LOGI(TAG, "Test 1: Red screen");
    tft_display_clear(0xF800);  // Red
    vTaskDelay(pdMS_TO_TICKS(1000));
    
    ESP_LOGI(TAG, "Test 2: Green screen");
    tft_display_clear(0x07E0);  // Green
    vTaskDelay(pdMS_TO_TICKS(1000));
    
    ESP_LOGI(TAG, "Test 3: Blue screen");
    tft_display_clear(0x001F);  // Blue
    vTaskDelay(pdMS_TO_TICKS(1000));
    
    ESP_LOGI(TAG, "Test 4: White screen");
    tft_display_clear(0xFFFF);  // White
    vTaskDelay(pdMS_TO_TICKS(1000));
    
    ESP_LOGI(TAG, "Test 5: Black screen with text");
    tft_display_clear(0x0000);  // Black
    vTaskDelay(pdMS_TO_TICKS(500));
    
    // Test text rendering
    tft_display_set_cursor(5, 5);
    tft_display_println("Hello World!", TFT_WHITE);
    tft_display_set_cursor(5, 20);
    tft_display_println("Josho", TFT_GREEN);
    tft_display_set_cursor(5, 35);
    tft_display_println("Display Test", TFT_YELLOW);
    
    // Test UTF-8 support
    tft_display_set_cursor(5, 50);
    tft_display_println("Größe: 128x160", TFT_CYAN);
    tft_display_set_cursor(5, 65);
    tft_display_println("Müller", TFT_MAGENTA);
    tft_display_set_cursor(5, 80);
    tft_display_println("Café déjà-vu", TFT_RED);
    tft_display_set_cursor(5, 95);
    tft_display_println("Preis: 1,99 €", TFT_GREEN);
    
    vTaskDelay(pdMS_TO_TICKS(3000));
    
    ESP_LOGI(TAG, "Display test completed");
} 

void tft_display_set_rotation(uint8_t rotation) {
    _tft_spi_write_command(ST7735_MADCTL);
    switch (rotation % 4) {
        case 0: _tft_spi_write_data(0x00); break; // Portrait
        case 1: _tft_spi_write_data(0x60); break; // Landscape
        case 2: _tft_spi_write_data(0xC0); break; // Inverted Portrait
        case 3: _tft_spi_write_data(0xA0); break; // Inverted Landscape
    }
}

void tft_display_set_cursor(uint16_t x, uint16_t y) {
    cursor_x = x;
    cursor_y = y;
}

static void tft_display_draw_pixel_unlocked(uint16_t x, uint16_t y, uint16_t color);

void tft_display_draw_pixel(uint16_t x, uint16_t y, uint16_t color) {
    LOCK();
    tft_display_draw_pixel_unlocked(x, y, color);
    UNLOCK();
}

static void tft_display_draw_pixel_unlocked(uint16_t x, uint16_t y, uint16_t color) {
    if (x >= TFT_WIDTH || y >= TFT_HEIGHT) return;
    
    // Set window to single pixel with landscape mode offsets
    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));  // Row offset for landscape
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));
    
    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));  // Column offset for landscape
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));
    
    _tft_spi_write_command(ST7735_RAMWR);
    _tft_spi_write_word(color);
}

static void tft_display_draw_char_unlocked(char c, uint16_t x, uint16_t y, uint16_t color);

void tft_display_draw_char(char c, uint16_t x, uint16_t y, uint16_t color) {
    LOCK();
    tft_display_draw_char_unlocked(c, x, y, color);
    UNLOCK();
}

static void tft_display_draw_char_unlocked(char c, uint16_t x, uint16_t y, uint16_t color) {
    // Bounds check - skip if character would be entirely off-screen
    if (x >= TFT_WIDTH || y >= TFT_HEIGHT) {
        return; // Character is off-screen
    }

    unsigned char uc = (unsigned char)c;

    if (s_font == TFT_FONT_5X5) {
        const uint8_t *rows = (uc <= 127) ? font5x5_glyph((char)uc) : NULL;
        if (!rows) {
            rows = font5x5_blank;
        }

        if (text_size == 1) {
            uint8_t buffer[6 * FONT5X5_CELL_H * 2];
            int idx = 0;
            for (int row = 0; row < FONT5X5_CELL_H; row++) {
                uint8_t rb = rows[row];
                for (int col = 0; col < FONT5X5_CELL_W; col++) {
                    bool is_pixel_on = (col < 5) && ((rb >> (4 - col)) & 1);
                    uint16_t px_color = is_pixel_on ? color : text_bg_color;
                    buffer[idx++] = (uint8_t)(px_color >> 8);
                    buffer[idx++] = (uint8_t)(px_color & 0xFF);
                }
            }

            _tft_spi_write_command(ST7735_CASET);
            _tft_spi_write_data(0x00);
            _tft_spi_write_data(X_TO_LCD(x));
            _tft_spi_write_data(0x00);
            _tft_spi_write_data(X_TO_LCD(x + FONT5X5_CELL_W - 1));

            _tft_spi_write_command(ST7735_RASET);
            _tft_spi_write_data(0x00);
            _tft_spi_write_data(Y_TO_LCD(y));
            _tft_spi_write_data(0x00);
            _tft_spi_write_data(Y_TO_LCD(y + FONT5X5_CELL_H - 1));

            _tft_spi_write_command(ST7735_RAMWR);
            gpio_set_level(TFT_DC, 1);
            spi_transaction_t trans = {
                .length = FONT5X5_CELL_W * FONT5X5_CELL_H * 16,
                .tx_buffer = buffer,
            };
            esp_err_t err = spi_device_transmit(spi, &trans);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            }
        } else {
            for (int row = 0; row < FONT5X5_CELL_H; row++) {
                uint8_t rb = rows[row];
                for (int col = 0; col < 5; col++) {
                    if ((rb >> (4 - col)) & 1) {
                        for (uint8_t dx = 0; dx < text_size; dx++) {
                            for (uint8_t dy = 0; dy < text_size; dy++) {
                                tft_display_draw_pixel(x + col * text_size + dx,
                                                       y + row * text_size + dy, color);
                            }
                        }
                    }
                }
            }
        }
        return;
    }

    uint32_t font_index = codepoint_to_font_index(c);
    if (font_index >= FONT_SIZE) {
        font_index = 0; // fallback to space for unsupported characters
    }

    const uint8_t* char_data = font5x8[font_index];

    // Handle scaling
    if (text_size == 1) {
        // Optimized path for size 1 (most common)
        uint8_t buffer[6 * 8 * 2]; // 6x8 font (5px char + 1px spacing), 2 bytes per pixel
        int idx = 0;

        // Build character buffer with 6 columns (5px char + 1px spacing).
        // font5x8 is row-major: char_data[row] bits 4..0 = columns MSB=left.
        for (int row = 0; row < 8; row++) {
            uint8_t rb = char_data[row];
            for (int col = 0; col < 6; col++) {
                bool is_pixel_on = (col < 5) && ((rb >> (4 - col)) & 1);
                uint16_t px_color = is_pixel_on ? color : text_bg_color;
                buffer[idx++] = (uint8_t)(px_color >> 8);
                buffer[idx++] = (uint8_t)(px_color & 0xFF);
            }
        }

        // Set window for character area (6 pixels wide)
        _tft_spi_write_command(ST7735_CASET);
        _tft_spi_write_data(0x00);
        _tft_spi_write_data(X_TO_LCD(x));
        _tft_spi_write_data(0x00);
        _tft_spi_write_data(X_TO_LCD(x + 5)); // 6 pixels wide

        _tft_spi_write_command(ST7735_RASET);
        _tft_spi_write_data(0x00);
        _tft_spi_write_data(Y_TO_LCD(y));
        _tft_spi_write_data(0x00);
        _tft_spi_write_data(Y_TO_LCD(y + 7)); // 8 pixels tall

        _tft_spi_write_command(ST7735_RAMWR);

        // Send entire character in one transaction
        gpio_set_level(TFT_DC, 1); // Data mode
        spi_transaction_t trans = {
            .length = 6 * 8 * 16, // 6x8 pixels, 16 bits each
            .tx_buffer = buffer,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
        }
    } else {
        // Scaled drawing (row-major font5x8)
        for (int row = 0; row < 8; row++) {
            uint8_t rb = char_data[row];
            for (int col = 0; col < 5; col++) {
                if ((rb >> (4 - col)) & 1) {
                    for (uint8_t dx = 0; dx < text_size; dx++) {
                        for (uint8_t dy = 0; dy < text_size; dy++) {
                            tft_display_draw_pixel(x + col * text_size + dx,
                                                   y + row * text_size + dy, color);
                        }
                    }
                }
            }
        }
    }
}

// Drawing utilities
static void tft_draw_fast_hline_unlocked(uint16_t x, uint16_t y, uint16_t w, uint16_t color);

void tft_draw_fast_hline(uint16_t x, uint16_t y, uint16_t w, uint16_t color) {
    LOCK();
    tft_draw_fast_hline_unlocked(x, y, w, color);
    UNLOCK();
}

static void tft_draw_fast_hline_unlocked(uint16_t x, uint16_t y, uint16_t w, uint16_t color) {
    if (x >= TFT_WIDTH || y >= TFT_HEIGHT) return;
    if ((x + w - 1) >= TFT_WIDTH) w = TFT_WIDTH - x;

    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x + w - 1));

    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));

    _tft_spi_write_command(ST7735_RAMWR);

    uint8_t color_bytes[2] = { color >> 8, color & 0xFF };
    gpio_set_level(TFT_DC, 1);

    for (int i = 0; i < w; i++) {
        spi_transaction_t trans = {
            .length = 16,
            .tx_buffer = color_bytes,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            return;
        }
    }
}

static void tft_draw_fast_vline_unlocked(uint16_t x, uint16_t y, uint16_t h, uint16_t color);

void tft_draw_fast_vline(uint16_t x, uint16_t y, uint16_t h, uint16_t color) {
    LOCK();
    tft_draw_fast_vline_unlocked(x, y, h, color);
    UNLOCK();
}

static void tft_draw_fast_vline_unlocked(uint16_t x, uint16_t y, uint16_t h, uint16_t color) {
    if (x >= TFT_WIDTH || y >= TFT_HEIGHT) return;
    if ((y + h - 1) >= TFT_HEIGHT) h = TFT_HEIGHT - y;

    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));

    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y + h - 1));

    _tft_spi_write_command(ST7735_RAMWR);

    uint8_t color_bytes[2] = { color >> 8, color & 0xFF };
    gpio_set_level(TFT_DC, 1);

    for (int i = 0; i < h; i++) {
        spi_transaction_t trans = {
            .length = 16,
            .tx_buffer = color_bytes,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            return;
        }
    }
}

void tft_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    tft_draw_fast_hline(x, y, w, color);
    tft_draw_fast_hline(x, y + h - 1, w, color);
    tft_draw_fast_vline(x, y, h, color);
    tft_draw_fast_vline(x + w - 1, y, h, color);
}

/* Push a full 160x80 frame. Pixels are RGB565 in display byte order
 * (big endian); fb must be DMA capable. */
static void tft_display_push_frame_unlocked(const uint16_t *fb);

void tft_display_push_frame(const uint16_t *fb) {
    LOCK();
    tft_display_push_frame_unlocked(fb);
    UNLOCK();
}

static void tft_display_push_frame_unlocked(const uint16_t *fb) {
    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(0));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(TFT_WIDTH - 1));

    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(0));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(TFT_HEIGHT - 1));

    _tft_spi_write_command(ST7735_RAMWR);
    gpio_set_level(TFT_DC, 1);

    const uint8_t *p = (const uint8_t *)fb;
    size_t left = (size_t)TFT_WIDTH * TFT_HEIGHT * 2;
    while (left) {
        size_t n = left > 4096 ? 4096 : left; /* bus max_transfer_sz */
        spi_transaction_t trans = {
            .length = n * 8,
            .tx_buffer = p,
        };
        if (spi_device_transmit(spi, &trans) != ESP_OK) {
            return;
        }
        p += n;
        left -= n;
    }
}

static void tft_fill_rect_unlocked(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);

void tft_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    LOCK();
    tft_fill_rect_unlocked(x, y, w, h, color);
    UNLOCK();
}

static void tft_fill_rect_unlocked(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
    if ((x >= TFT_WIDTH) || (y >= TFT_HEIGHT)) return;
    if ((x + w - 1) >= TFT_WIDTH)  w = TFT_WIDTH - x;
    if ((y + h - 1) >= TFT_HEIGHT) h = TFT_HEIGHT - y;

    _tft_spi_write_command(ST7735_CASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(X_TO_LCD(x + w - 1));

    _tft_spi_write_command(ST7735_RASET);
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y));
    _tft_spi_write_data(0x00);
    _tft_spi_write_data(Y_TO_LCD(y + h - 1));

    _tft_spi_write_command(ST7735_RAMWR);

    uint8_t color_bytes[2] = { color >> 8, color & 0xFF };
    gpio_set_level(TFT_DC, 1);
    int total_pixels = w * h;

    const int chunk_size = 256;
    uint8_t buffer[chunk_size * 2];
    for (int i = 0; i < chunk_size * 2; i += 2) {
        buffer[i] = color_bytes[0];
        buffer[i + 1] = color_bytes[1];
    }

    while (total_pixels > 0) {
        int to_write = (total_pixels > chunk_size) ? chunk_size : total_pixels;

        spi_transaction_t trans = {
            .length = to_write * 16,
            .tx_buffer = buffer,
        };
        esp_err_t err = spi_device_transmit(spi, &trans);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed: %s", esp_err_to_name(err));
            return;
        }

        total_pixels -= to_write;
    }
}

void tft_draw_line(int x0, int y0, int x1, int y1, uint16_t color) {
    int dx = abs(x1 - x0);
    int dy = -abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    while (true) {
        tft_display_draw_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
} 

/* ---- themed screen helpers ------------------------------------------------ */

void tft_ui_title(const char *title) {
    tft_display_clear(THEME_BG);
    tft_display_set_text_size(1);
    const uint16_t lh = tft_display_line_height();
    tft_display_set_text_color(THEME_TITLE, THEME_BG);
    tft_display_set_cursor(4, 2);
    tft_display_print(title, THEME_TITLE);
    tft_draw_fast_hline(0, 2 + lh + 1, TFT_WIDTH, THEME_ACCENT);
    left_margin = 4;
    tft_display_set_cursor(4, 2 + lh + 4);
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
}

void tft_ui_hint(const char *text) {
    const uint16_t lh = tft_display_line_height();
    uint16_t x = cursor_x, y = cursor_y;
    tft_display_set_text_color(THEME_HINT, THEME_BG);
    tft_display_set_cursor(4, TFT_HEIGHT - lh);
    tft_display_print(text, THEME_HINT);
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
    cursor_x = x;
    cursor_y = y;
}

/* The action row at the bottom of an app screen: one selected entry,
 * drawn like a selected menu item. A long press runs it. */
void tft_ui_action(const char *label) {
    const uint16_t lh = tft_display_line_height();
    const uint16_t y = TFT_HEIGHT - lh;
    uint16_t x = cursor_x, cy = cursor_y;
    tft_fill_rect(0, y, TFT_WIDTH, lh, THEME_SELECT);
    tft_fill_rect(0, y, 2, lh, THEME_ACCENT);
    tft_display_set_text_color(THEME_TEXT, THEME_SELECT);
    tft_display_set_cursor(6, y);
    tft_display_print(label, THEME_TEXT);
    tft_display_set_text_color(THEME_TEXT, THEME_BG);
    cursor_x = x;
    cursor_y = cy;
}

/* Long-press progress: fills the accent line under the title from the
 * left. Every screen starts with tft_ui_title, so the line is always at
 * the same place and can be restored exactly. width 0 restores it. */
#define HOLD_BAR_Y  (2 + 8 + 1)
#define HOLD_BAR_H  3

void tft_ui_hold_bar(uint16_t width)
{
    static uint16_t shown;
    if (width > TFT_WIDTH)
        width = TFT_WIDTH;
    LOCK();
    if (width == 0) {
        if (shown) {
            tft_draw_fast_hline(0, HOLD_BAR_Y, TFT_WIDTH, THEME_ACCENT);
            tft_fill_rect(0, HOLD_BAR_Y + 1, TFT_WIDTH, HOLD_BAR_H - 1, THEME_BG);
        }
    } else if (width != shown) {
        /* Whole bar, not only the new part: an app may have redrawn its
         * screen while the button was held */
        tft_fill_rect(0, HOLD_BAR_Y, width, HOLD_BAR_H, THEME_TITLE);
    }
    shown = width;
    UNLOCK();
}
