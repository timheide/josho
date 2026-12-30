#pragma once
#include "freertos/FreeRTOS.h"
static inline TickType_t xTaskGetTickCount(void){ return 0; }
static inline void vTaskDelay(TickType_t t){ (void)t; }
static inline void vTaskDelayUntil(TickType_t *w, TickType_t t){ (void)w;(void)t; }
