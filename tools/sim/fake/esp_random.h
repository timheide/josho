#pragma once
#include <stdint.h>
static inline uint32_t esp_random(void){ return 0x9E3779B9u; } /* fixed seed -> deterministic */
