/* Host reimplementation of the tft_display public API, drawing into a
 * logical 160x80 RGB565 framebuffer. The pixel math mirrors
 * components/tft_display/tft_display.c; the fonts are the real headers. */
#include <stddef.h>
#include "tft_display.h"
#include "font5x8.h"
#include "font5x5.h"
#include "sim.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

uint16_t g_fb[SW*SH];
int g_boot_stride = 2;

/* ---- text state (same defaults as the firmware) ---- */
static uint16_t cursor_x = 0, cursor_y = 0;
static uint16_t text_color = TFT_WHITE, text_bg_color = THEME_BG;
static uint16_t left_margin = 0;
static uint8_t  text_size = 1;
static tft_font_t s_font = TFT_FONT_5X5;
static const uint8_t font5x5_blank[5] = {0,0,0,0,0};

static inline void px(int x, int y, uint16_t c){
    if ((unsigned)x < SW && (unsigned)y < SH) g_fb[y*SW + x] = c;
}

void tft_display_init(void){ }
void tft_display_set_rotation(uint8_t r){ (void)r; }
void tft_display_backlight(bool on){ (void)on; }
bool tft_display_backlight_is_on(void){ return true; }

void tft_display_clear(uint16_t color){
    for (int i=0;i<SW*SH;i++) g_fb[i]=color;
    cursor_x=0; cursor_y=0; left_margin=0; text_bg_color=color;
}
void tft_display_draw_pixel(uint16_t x,uint16_t y,uint16_t c){ px(x,y,c); }
void tft_display_set_cursor(uint16_t x,uint16_t y){ cursor_x=x; cursor_y=y; }
void tft_display_set_text_color(uint16_t c,uint16_t bg){ text_color=c; text_bg_color=bg; }
void tft_display_set_text_size(uint8_t s){ text_size = s?s:1; }
void tft_display_set_font(tft_font_t f){ s_font=f; }
uint16_t tft_display_line_height(void){ return (s_font==TFT_FONT_5X5?FONT5X5_CELL_H:8)*text_size; }
uint16_t tft_display_char_cell_width(void){ return (s_font==TFT_FONT_5X5?FONT5X5_CELL_W:6)*text_size; }

void tft_display_draw_char(char c,uint16_t x,uint16_t y,uint16_t color){
    if (x>=SW||y>=SH) return;
    unsigned char uc=(unsigned char)c;
    if (s_font==TFT_FONT_5X5){
        const uint8_t *rows=(uc<=127)?font5x5_glyph((char)uc):NULL;
        if(!rows) rows=font5x5_blank;
        for(int row=0;row<FONT5X5_CELL_H;row++){
            uint8_t rb=rows[row];
            for(int col=0;col<FONT5X5_CELL_W;col++){
                int on=(col<5)&&((rb>>(4-col))&1);
                px(x+col,y+row,on?color:text_bg_color);
            }
        }
        return;
    }
    uint32_t fi=codepoint_to_font_index(c);
    if(fi>=FONT_SIZE) fi=0;
    const uint8_t *cd=font5x8[fi];
    for(int row=0;row<8;row++){
        uint8_t rb=cd[row];
        for(int col=0;col<6;col++){
            int on=(col<5)&&((rb>>(4-col))&1);
            px(x+col,y+row,on?color:text_bg_color);
        }
    }
}

void tft_display_print(const char* text,uint16_t color){
    if(!text) return;
    uint16_t cw=tft_display_char_cell_width(), ch=tft_display_line_height();
    while(*text){
        uint8_t c=utf8_to_codepoint(&text);
        if(c=='\n'){ cursor_x=0; cursor_y+=ch; }
        else if(c=='\r'){ cursor_x=0; }
        else{
            if(cursor_x+cw>SW){ cursor_x=left_margin; cursor_y+=ch; }
            if(cursor_y+ch>SH) return;
            tft_display_draw_char(c,cursor_x,cursor_y,color);
            cursor_x+=cw;
        }
    }
}
void tft_display_println(const char* text,uint16_t color){
    tft_display_print(text,color);
    cursor_x=left_margin;
    uint16_t ch=tft_display_line_height();
    if(cursor_y+ch<=SH) cursor_y+=ch;
}
void tft_display_printf(uint16_t color,const char* fmt,...){
    char buf[128]; va_list ap; va_start(ap,fmt);
    vsnprintf(buf,sizeof(buf),fmt,ap); va_end(ap);
    tft_display_print(buf,color);
}

void tft_fill_rect(uint16_t x,uint16_t y,uint16_t w,uint16_t h,uint16_t color){
    if(x>=SW||y>=SH) return;
    if(x+w>SW) w=SW-x;
    if(y+h>SH) h=SH-y;
    for(int yy=0;yy<h;yy++) for(int xx=0;xx<w;xx++) g_fb[(y+yy)*SW+(x+xx)]=color;
}
void tft_draw_fast_hline(uint16_t x,uint16_t y,uint16_t w,uint16_t color){ tft_fill_rect(x,y,w,1,color); }
void tft_draw_fast_vline(uint16_t x,uint16_t y,uint16_t h,uint16_t color){ tft_fill_rect(x,y,1,h,color); }
void tft_draw_rect(uint16_t x,uint16_t y,uint16_t w,uint16_t h,uint16_t color){
    tft_draw_fast_hline(x,y,w,color); tft_draw_fast_hline(x,y+h-1,w,color);
    tft_draw_fast_vline(x,y,h,color); tft_draw_fast_vline(x+w-1,y,h,color);
}
void tft_draw_line(int x0,int y0,int x1,int y1,uint16_t color){
    int dx=x1-x0, dy=y1-y0, n=(dx<0?-dx:dx)>(dy<0?-dy:dy)?(dx<0?-dx:dx):(dy<0?-dy:dy);
    if(n==0){ px(x0,y0,color); return; }
    for(int i=0;i<=n;i++) px(x0+dx*i/n, y0+dy*i/n, color);
}

/* boot_anim pushes a full frame (byte-swapped RGB565); unswap into g_fb. */
void tft_display_push_frame(const uint16_t *fb){
    for(int i=0;i<SW*SH;i++){ uint16_t v=fb[i]; g_fb[i]=(uint16_t)((v>>8)|(v<<8)); }
    static int n=0;
    if(n % g_boot_stride == 0) sim_emit(20*g_boot_stride);
    n++;
}

/* ---- themed helpers (mirror tft_display.c) ---- */
void tft_ui_title(const char *title){
    tft_display_clear(THEME_BG);
    tft_display_set_text_size(1);
    const uint16_t lh=tft_display_line_height();
    tft_display_set_text_color(THEME_TITLE,THEME_BG);
    tft_display_set_cursor(4,2);
    tft_display_print(title,THEME_TITLE);
    tft_draw_fast_hline(0,2+lh+1,SW,THEME_ACCENT);
    left_margin=4;
    tft_display_set_cursor(4,2+lh+4);
    tft_display_set_text_color(THEME_TEXT,THEME_BG);
}
void tft_ui_hint(const char *text){
    const uint16_t lh=tft_display_line_height();
    uint16_t x=cursor_x,y=cursor_y;
    tft_display_set_text_color(THEME_HINT,THEME_BG);
    tft_display_set_cursor(4,SH-lh);
    tft_display_print(text,THEME_HINT);
    tft_display_set_text_color(THEME_TEXT,THEME_BG);
    cursor_x=x; cursor_y=y;
}
void tft_ui_action(const char *label){
    const uint16_t lh=tft_display_line_height();
    const uint16_t y=SH-lh; uint16_t x=cursor_x,cy=cursor_y;
    tft_fill_rect(0,y,SW,lh,THEME_SELECT);
    tft_fill_rect(0,y,2,lh,THEME_ACCENT);
    tft_display_set_text_color(THEME_TEXT,THEME_SELECT);
    tft_display_set_cursor(6,y);
    tft_display_print(label,THEME_TEXT);
    tft_display_set_text_color(THEME_TEXT,THEME_BG);
    cursor_x=x; cursor_y=cy;
}
#define HOLD_BAR_Y (2+8+1)
#define HOLD_BAR_H 3
void tft_ui_hold_bar(uint16_t width){
    static uint16_t shown;
    if(width>SW) width=SW;
    if(width==0){
        if(shown){ tft_draw_fast_hline(0,HOLD_BAR_Y,SW,THEME_ACCENT);
                   tft_fill_rect(0,HOLD_BAR_Y+1,SW,HOLD_BAR_H-1,THEME_BG); }
    } else if(width!=shown){
        tft_fill_rect(0,HOLD_BAR_Y,width,HOLD_BAR_H,THEME_TITLE);
    }
    shown=width;
}
