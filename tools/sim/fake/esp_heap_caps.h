#pragma once
#include <stdlib.h>
#define MALLOC_CAP_DMA 0
#define MALLOC_CAP_INTERNAL 0
static inline void *heap_caps_malloc(size_t s, int caps){ (void)caps; return malloc(s); }
