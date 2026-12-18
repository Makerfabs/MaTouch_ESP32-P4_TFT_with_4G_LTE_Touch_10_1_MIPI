#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t display_init(void);
esp_err_t display_draw_rgb565(const uint8_t *rgb565, int image_width, int image_height);

#ifdef __cplusplus
}
#endif
