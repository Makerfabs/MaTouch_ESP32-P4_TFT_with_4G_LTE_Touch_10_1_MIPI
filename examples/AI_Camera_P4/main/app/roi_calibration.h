#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t roi_calibration_init(void);
void roi_calibration_submit_rgb565(const uint8_t *rgb565_data, int image_width, int image_height);

#ifdef __cplusplus
}
#endif
