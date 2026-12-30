#ifndef RUBBER_DUCKY_H
#define RUBBER_DUCKY_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Lifecycle
esp_err_t rubber_ducky_init(void);
void      rubber_ducky_deinit(void);
bool      rubber_ducky_is_running(void);

#ifdef __cplusplus
}
#endif

#endif // RUBBER_DUCKY_H
