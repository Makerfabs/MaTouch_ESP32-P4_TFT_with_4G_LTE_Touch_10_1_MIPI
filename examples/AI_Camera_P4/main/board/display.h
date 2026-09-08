#pragma once

#include <stdint.h>

#include "esp_err.h"

esp_err_t display_init(void);
esp_err_t display_draw_rgb565(const uint8_t *rgb565, int image_width, int image_height);
void display_set_ocr_reading(const char *reading);
void display_set_water_reading(const char *reading);
void display_clear_ocr_reading(void);
