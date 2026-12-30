#pragma once
#include <stdint.h>
#define SW 160
#define SH 80
extern uint16_t g_fb[SW*SH];          /* normal (non-swapped) RGB565 */
void sim_emit(int duration_ms);        /* write current g_fb as a frame */
extern int g_boot_stride;              /* capture every Nth boot frame */
