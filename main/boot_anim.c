/*
 * Josho boot animation (~2.4 s), synthwave style:
 *   - sky gradient, striped retro sun rising on the horizon
 *   - neon perspective grid scrolling towards the viewer
 *   - "JOSHO" glitches in (row tearing + cyan/magenta split), settles into a
 *     chrome logo with a dark outline, a highlight sweeps across it
 *   - CRT scanlines, fade in / fade out
 *
 * Every frame is rendered into a RAM framebuffer and pushed in one go.
 * The letters are drawn from distance fields (capsules and arcs), so they
 * are anti-aliased instead of being a scaled bitmap font.
 */
#include "boot_anim.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "tft_display.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define W        TFT_WIDTH
#define H        TFT_HEIGHT
#define HORIZON  47
#define SUN_R    24
#define T_END    2400   /* ms */
#define FRAME_MS 20

/* Logo: 5 letters, 20 px wide, 26 px high, 5 px apart = 120 x 26.
 * The masks have a 4 px margin for the outline. */
#define LETTER_W 20
#define LETTER_H 26
#define LETTER_STEP 25
#define STROKE_R 3.0f
#define MARGIN   4
#define LW       (5 * LETTER_STEP - (LETTER_STEP - LETTER_W) + 2 * MARGIN)   /* 128 */
#define LH       (LETTER_H + 2 * MARGIN)                                     /* 34 */
#define LX0      ((W - LW) / 2)
#define LY0      6

typedef struct { int16_t r, g, b; } rgb_t;

static uint16_t *s_fb;
static uint8_t *s_fill;
static uint8_t *s_out;
static rgb_t s_sky[HORIZON];
static rgb_t s_chrome[LH];
static int8_t s_row_off[LH];
static uint32_t s_rng;

/* ---- small helpers ----------------------------------------------------- */

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline rgb_t C(int r, int g, int b) { return (rgb_t){ (int16_t)r, (int16_t)g, (int16_t)b }; }

static inline rgb_t mix(rgb_t a, rgb_t b, int al) /* al 0..256 */
{
    return C(a.r + (((b.r - a.r) * al) >> 8), a.g + (((b.g - a.g) * al) >> 8),
             a.b + (((b.b - a.b) * al) >> 8));
}

static inline rgb_t add(rgb_t a, rgb_t b, int al)
{
    int r = a.r + ((b.r * al) >> 8), g = a.g + ((b.g * al) >> 8), bl = a.b + ((b.b * al) >> 8);
    return C(r > 255 ? 255 : r, g > 255 ? 255 : g, bl > 255 ? 255 : bl);
}

static inline uint16_t pack(rgb_t c, int bright)
{
    int r = (c.r * bright) >> 8, g = (c.g * bright) >> 8, b = (c.b * bright) >> 8;
    uint16_t v = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((v >> 8) | (v << 8)); /* display wants big endian */
}

static inline uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static inline float ease_out(float x) { x = clampf(x, 0, 1); return 1 - (1 - x) * (1 - x) * (1 - x); }

/* ---- letter geometry (centre-line distances, y pointing down) ---------- */

static float d_capsule(float px, float py, float ax, float ay, float bx, float by)
{
    float pax = px - ax, pay = py - ay, bax = bx - ax, bay = by - ay;
    float h = clampf((pax * bax + pay * bay) / (bax * bax + bay * bay), 0, 1);
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

/* Arc from angle a0 to a1 (radians, clockwise on screen). */
static float d_arc(float px, float py, float cx, float cy, float r, float a0, float a1)
{
    const float two_pi = 6.2831853f;
    float dx = px - cx, dy = py - cy;
    float a = atan2f(dy, dx);
    float rel = fmodf(a - a0 + 2 * two_pi, two_pi);
    float span = fmodf(a1 - a0 + 2 * two_pi, two_pi);
    if (rel <= span)
        return fabsf(sqrtf(dx * dx + dy * dy) - r);
    float e0x = cx + r * cosf(a0) - px, e0y = cy + r * sinf(a0) - py;
    float e1x = cx + r * cosf(a1) - px, e1y = cy + r * sinf(a1) - py;
    return fminf(sqrtf(e0x * e0x + e0y * e0y), sqrtf(e1x * e1x + e1y * e1y));
}

#define DEG(x) ((x) * 0.01745329f)

static float d_letter(int idx, float x, float y)
{
    switch (idx) {
    case 0: /* J */
        return fminf(fminf(d_capsule(x, y, 6, 3, 16, 3), d_capsule(x, y, 16, 3, 16, 16)),
                     d_arc(x, y, 10, 16, 6, DEG(0), DEG(180)));
    case 1:
    case 4: /* O: stadium */
        return fabsf(d_capsule(x, y, 10, 10, 10, 16) - 7);
    case 2: /* S: two arcs */
        return fminf(d_arc(x, y, 10, 8, 5, DEG(90), DEG(330)),
                     d_arc(x, y, 10, 18, 5, DEG(-90), DEG(150)));
    case 3: /* H */
        return fminf(fminf(d_capsule(x, y, 3, 3, 3, 23), d_capsule(x, y, 17, 3, 17, 23)),
                     d_capsule(x, y, 3, 13, 17, 13));
    }
    return 1e9f;
}

static void build_logo(void)
{
    for (int my = 0; my < LH; my++) {
        for (int mx = 0; mx < LW; mx++) {
            float px = mx - MARGIN + 0.5f, py = my - MARGIN + 0.5f;
            float d = 1e9f;
            for (int i = 0; i < 5; i++)
                d = fminf(d, d_letter(i, px - i * LETTER_STEP, py));
            d -= STROKE_R;
            s_fill[my * LW + mx] = (uint8_t)(clampf(0.5f - d, 0, 1) * 255);
            s_out[my * LW + mx] = (uint8_t)(clampf(0.5f - (d - 1.8f), 0, 1) * 255);
        }
    }

    /* 80s chrome: bright top, hard dark band at the middle, light bottom */
    for (int y = 0; y < LH; y++) {
        float t = clampf((y - MARGIN) / (float)LETTER_H, 0, 1);
        rgb_t c;
        if (t < 0.46f)
            c = mix(C(255, 255, 255), C(140, 230, 255), (int)(t / 0.46f * 256));
        else if (t < 0.54f)
            c = C(25, 70, 190);
        else
            c = mix(C(60, 140, 235), C(210, 245, 255), (int)((t - 0.54f) / 0.46f * 256));
        s_chrome[y] = c;
    }

    for (int y = 0; y < HORIZON; y++) {
        float t = y / (float)(HORIZON - 1);
        s_sky[y] = t < 0.7f ? mix(C(6, 4, 24), C(55, 10, 80), (int)(t / 0.7f * 256))
                            : mix(C(55, 10, 80), C(210, 40, 130), (int)((t - 0.7f) / 0.3f * 256));
    }
}

static inline int sample(const uint8_t *m, int x, int y)
{
    if (x < 0 || x >= LW || y < 0 || y >= LH)
        return 0;
    return m[y * LW + x];
}

/* ---- frame -------------------------------------------------------------- */

static void render(int t)
{
    /* global brightness: fade in / out */
    int bright = 256;
    if (t < 350)
        bright = t * 256 / 350;
    else if (t > T_END - 300)
        bright = (T_END - t) * 256 / 300;
    if (bright < 0)
        bright = 0;

    /* sun rises during the first 0.9 s */
    const float sun_cy = HORIZON + SUN_R * (1.0f - ease_out(t / 900.0f));
    const float stripe_top = sun_cy - SUN_R * 0.55f;
    const float stripe_scroll = t * 0.006f;

    /* horizontal grid lines, scrolling towards the viewer */
    uint8_t hline[H] = {0};
    const float phase = fmodf(t * 0.0016f, 1.0f);
    for (int k = 0; k < 14; k++) {
        float z = (k + 1 - phase) * 0.45f;
        float y = HORIZON + 8.0f / z;
        if (y >= H - 0.5f)
            continue;
        int yi = (int)y;
        float fr = y - yi;
        int inten = (int)(clampf(1.3f - z * 0.35f, 0.25f, 1) * 255);
        if (yi > HORIZON && yi < H)
            hline[yi] = (uint8_t)fmaxf(hline[yi], inten * (1 - fr));
        if (yi + 1 > HORIZON && yi + 1 < H)
            hline[yi + 1] = (uint8_t)fmaxf(hline[yi + 1], inten * fr);
    }

    /* logo state */
    int logo_a = 0, split = 0;
    bool glitch = false;
    memset(s_row_off, 0, sizeof(s_row_off));
    if (t >= 500) {
        logo_a = t < 620 ? (t - 500) * 256 / 120 : 256;
        if (t < 1100) {
            float g = 1.0f - (t - 500) / 600.0f;
            glitch = true;
            split = (int)(g * 4.0f + 0.5f);
            for (int y = 0; y < LH; y += 3) {
                int off = 0;
                if ((int)(rnd() % 100) < (int)(45 * g))
                    off = (int)(((int)(rnd() % 21) - 10) * g);
                for (int k = 0; k < 3 && y + k < LH; k++)
                    s_row_off[y + k] = (int8_t)off;
            }
            if ((int)(rnd() % 100) < (int)(15 * g))
                logo_a = logo_a * 100 / 256;
        }
    }
    const float shine_pos = (t >= 1150 && t < 1650) ? -20 + (t - 1150) / 500.0f * (LW + 40) : -1000;

    const rgb_t line_col = C(255, 50, 210);
    const rgb_t outline = C(18, 3, 40);

    for (int y = 0; y < H; y++) {
        int row_bright = (y & 1) ? (bright * 225) >> 8 : bright; /* CRT scanlines */
        uint16_t *row = &s_fb[y * W];

        /* floor row constants */
        float f = 0, sx = 0;
        rgb_t floor_base = {0};
        int vint = 0;
        if (y >= HORIZON) {
            f = (y - HORIZON) / (float)(H - 1 - HORIZON);
            sx = 2.0f + f * 26.0f;
            floor_base = mix(C(40, 6, 60), C(8, 0, 22), (int)(f * 256));
            /* haze: lines fade out towards the horizon, where they would
             * be closer together than the pixel grid */
            float haze = clampf((sx - 3.0f) / 6.0f, 0, 1);
            vint = (int)((0.25f + 0.75f * f) * haze * 256);
        }

        for (int x = 0; x < W; x++) {
            rgb_t c;
            if (y < HORIZON) {
                c = s_sky[y];
                float dx = x - 80 + 0.5f, dy = y - sun_cy + 0.5f;
                float d = sqrtf(dx * dx + dy * dy);
                /* soft glow around the sun */
                float glow = clampf(1.0f - (d - SUN_R) / 12.0f, 0, 1) * 0.35f;
                if (glow > 0)
                    c = add(c, C(255, 60, 140), (int)(glow * 256));
                float cov = clampf(SUN_R - d + 0.5f, 0, 1);
                if (cov > 0 && y > stripe_top) {
                    float rel = (y - stripe_top) / (SUN_R * 0.55f);
                    float gap = 0.6f + rel * 2.6f;
                    if (fmodf(y - stripe_top + stripe_scroll, 5.0f) < gap)
                        cov = 0;
                }
                if (cov > 0) {
                    float v = clampf((y - (sun_cy - SUN_R)) / (float)SUN_R, 0, 1);
                    rgb_t sun = mix(C(255, 230, 100), C(255, 45, 150), (int)(v * 256));
                    c = mix(c, sun, (int)(cov * 256));
                }
            } else if (y == HORIZON) {
                c = C(255, 120, 230);
            } else {
                c = floor_base;
                int li = (int)(hline[y] * clampf(f * 3.0f, 0.15f, 1));
                /* converging vertical lines, anti-aliased */
                float k = (x + 0.5f - 80.0f) / sx;
                float kk = roundf(k);
                float dist = fabsf(k - kk) * sx;
                /* a line with slope dx/dy covers that many pixels per row */
                float half = 0.5f * fmaxf(1.0f, fabsf(kk) * 26.0f / (H - 1 - HORIZON));
                int vi = (int)(clampf(half + 0.5f - dist, 0, 1) * vint);
                if (vi > li)
                    li = vi;
                if (li)
                    c = add(c, line_col, li);
            }

            /* logo */
            if (logo_a && y >= LY0 && y < LY0 + LH && x >= LX0 && x < LX0 + LW) {
                int ly = y - LY0;
                int lx = x - LX0 - s_row_off[ly];
                int o = sample(s_out, lx, ly);
                if (o)
                    c = mix(c, outline, (o * logo_a) >> 8);
                if (glitch && split) {
                    int cy_ = sample(s_fill, lx + split, ly), mg = sample(s_fill, lx - split, ly);
                    if (cy_)
                        c = add(c, C(0, 210, 255), (cy_ * logo_a * 230) >> 16);
                    if (mg)
                        c = add(c, C(255, 0, 190), (mg * logo_a * 230) >> 16);
                }
                int fl = sample(s_fill, lx, ly);
                if (fl) {
                    rgb_t chrome = s_chrome[ly];
                    if (shine_pos > -999) {
                        float sd = fabsf(lx + ly * 0.7f - shine_pos);
                        int b = (int)(clampf(1.0f - sd / 6.0f, 0, 1) * 235);
                        if (b)
                            chrome = mix(chrome, C(255, 255, 255), b);
                    }
                    int a = (fl * logo_a) >> 8;
                    if (glitch && split)
                        a = (a * 220) >> 8;
                    c = mix(c, chrome, a);
                }
            }
            row[x] = pack(c, row_bright);
        }
    }
}

void boot_anim_play(void)
{
    s_fb = heap_caps_malloc(W * H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_fill = malloc(LW * LH);
    s_out = malloc(LW * LH);
    if (!s_fb || !s_fill || !s_out)
        goto done;

    s_rng = esp_random() | 1;
    build_logo();

    const int64_t t0 = esp_timer_get_time();
    TickType_t wake = xTaskGetTickCount();
    int frames = 0;
    for (;;) {
        int t = (int)((esp_timer_get_time() - t0) / 1000);
        if (t > T_END)
            break;
        render(t);
        tft_display_push_frame(s_fb);
        frames++;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(FRAME_MS));
    }
    ESP_LOGI("boot_anim", "%d frames in %d ms", frames, T_END);

done:
    free(s_fb);
    free(s_fill);
    free(s_out);
    s_fb = NULL;
    s_fill = s_out = NULL;
    tft_display_clear(TFT_BLACK);
}
