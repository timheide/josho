/* Drives the simulator: real boot animation, then the menu click-through,
 * then USB Drive, writing one PPM per captured frame plus a manifest (file + duration ms).
 * The menu drawing mirrors main/main.c. */
#include "tft_display.h"
#include "boot_anim.h"
#include "sim.h"
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>

/* ---- frame output ---- */
static int s_frame = 0;
static FILE *s_manifest;

void sim_emit(int duration_ms){
    char path[256];
    snprintf(path,sizeof(path),"%s/%04d.ppm", getenv("OUTDIR"), s_frame);
    FILE *f=fopen(path,"wb");
    fprintf(f,"P6\n%d %d\n255\n",SW,SH);
    for(int i=0;i<SW*SH;i++){
        uint16_t v=g_fb[i];
        int r=(v>>11)&0x1F, g=(v>>5)&0x3F, b=v&0x1F;
        unsigned char rgb[3]={ (unsigned char)((r*255+15)/31),
                               (unsigned char)((g*255+31)/63),
                               (unsigned char)((b*255+15)/31) };
        fwrite(rgb,1,3,f);
    }
    fclose(f);
    fprintf(s_manifest,"%04d.ppm %d\n", s_frame, duration_ms);
    s_frame++;
}

/* ===== menu mirror of main/main.c ===================================== */
#define MENU_ITEMS 11
static const char* menu_items[MENU_ITEMS] = {
    "USB Drive","USB Drive (MTP)","WiFi Files","WiFi Repeater","Rubber Ducky",
    "WiFi Setup","Clear WiFi","New Password","Boot to App","Update","Info"
};
#define MENU_WIFI_SETUP 5
#define MENU_SEPARATOR_BEFORE MENU_WIFI_SETUP
#define MENU_TOP   (2+8+4)
#define MENU_ROW_H 8
#define MENU_SEP_H 5
#define MENU_VIEW_H (SH-MENU_TOP)
#define MENU_BAR_X (SW-3)
static int current_menu_item=0, menu_offset=0;

static int menu_item_y(int i){ return i*MENU_ROW_H + (i>=MENU_SEPARATOR_BEFORE?MENU_SEP_H:0); }
static bool menu_item_fits(int i,int off){ return menu_item_y(i)+MENU_ROW_H-menu_item_y(off)<=MENU_VIEW_H; }
static int menu_offset_for(int item){
    int off=item<menu_offset?item:menu_offset;
    if(item==0) off=0;
    while(!menu_item_fits(item,off)) off++;
    return off;
}
static void menu_scroll_to_current(void){ menu_offset=menu_offset_for(current_menu_item); }
static void draw_menu_row(int mi){
    const uint16_t y=MENU_TOP+menu_item_y(mi)-menu_item_y(menu_offset);
    const bool sel=(mi==current_menu_item);
    const uint16_t bg=sel?THEME_SELECT:THEME_BG, fg=sel?THEME_TEXT:THEME_MUTED;
    tft_fill_rect(0,y,MENU_BAR_X-1,MENU_ROW_H,bg);
    if(sel) tft_fill_rect(0,y,2,MENU_ROW_H,THEME_ACCENT);
    tft_display_set_text_color(fg,bg);
    tft_display_set_cursor(6,y);
    tft_display_print(menu_items[mi],fg);
}
static void draw_menu_separator(void){
    if(menu_offset>=MENU_SEPARATOR_BEFORE || !menu_item_fits(MENU_SEPARATOR_BEFORE-1,menu_offset)) return;
    const int y=MENU_TOP+menu_item_y(MENU_SEPARATOR_BEFORE)-MENU_SEP_H-menu_item_y(menu_offset);
    tft_draw_fast_hline(6,y+MENU_SEP_H/2,MENU_BAR_X-10,THEME_SELECT);
}
static void draw_menu_scrollbar(void){
    const int total=menu_item_y(MENU_ITEMS);
    const int max_scroll=menu_item_y(menu_offset_for(MENU_ITEMS-1));
    tft_fill_rect(MENU_BAR_X,MENU_TOP,2,MENU_VIEW_H,THEME_SURFACE);
    const uint16_t th=MENU_VIEW_H*MENU_VIEW_H/total;
    const uint16_t ty=MENU_TOP+(max_scroll>0?(MENU_VIEW_H-th)*menu_item_y(menu_offset)/max_scroll:0);
    tft_fill_rect(MENU_BAR_X,ty,2,th,THEME_ACCENT);
}
static void draw_menu(void){
    tft_ui_title("Josho");
    if(menu_item_y(MENU_ITEMS)>MENU_VIEW_H) draw_menu_scrollbar();
    draw_menu_separator();
    for(int i=menu_offset;i<MENU_ITEMS&&menu_item_fits(i,menu_offset);i++) draw_menu_row(i);
}

/* A long press: the bar fills from 0.5 s to 1 s, as in button_task(). */
static void hold(void){
    tft_ui_hold_bar(0);
    for(int i=0;i<=10;i++){ tft_ui_hold_bar(1+(SW-1)*i/10); sim_emit(i==10?150:50); }
}

int main(void){
    char mani[256];
    snprintf(mani,sizeof(mani),"%s/manifest.txt", getenv("OUTDIR"));
    s_manifest=fopen(mani,"w");

    tft_display_init();

    /* 1) real boot animation */
    boot_anim_play();

    /* a short black hold after the animation */
    tft_display_clear(TFT_BLACK); sim_emit(250);

    /* 2) the menu, 5x8 font like the firmware */
    tft_display_set_font(TFT_FONT_5X8);
    current_menu_item=0; menu_offset=0;
    draw_menu(); sim_emit(900);

    /* click through every item once (wraps back to the top) */
    for(int k=0;k<MENU_ITEMS;k++){
        current_menu_item=(current_menu_item+1)%MENU_ITEMS;
        menu_scroll_to_current();
        draw_menu();
        sim_emit(k==MENU_ITEMS-1?1100:600);
    }

    /* 3) long press on "USB Drive": the bar fills, then the mode starts.
     * Mirrors enter_menu_item() in main/main.c with a 32 GB FAT32 card. */
    hold();
    tft_ui_title("USB Drive");
    tft_display_println("Starting...", THEME_WARN);
    sim_emit(500);
    tft_ui_title("USB Drive");
    tft_display_println("SD card exposed", THEME_INFO);
    tft_display_println("via USB", THEME_INFO);
    tft_display_println("Size: 29.7 GB", THEME_INFO);
    tft_display_println("FAT32 MBR", THEME_INFO);
    tft_display_println("", THEME_TEXT);
    tft_ui_action("Exit");
    sim_emit(3500);

    /* 4) long press on "Exit": back to the menu */
    hold();
    draw_menu(); sim_emit(1500);

    fclose(s_manifest);
    printf("frames: %d\n", s_frame);
    return 0;
}
