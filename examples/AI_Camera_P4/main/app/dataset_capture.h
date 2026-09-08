#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Starts USB Serial/JTAG command reception and the JPEG send worker. */
esp_err_t dataset_capture_init(void);

/** Queues the current RGB565 camera frame after the PC sends CAPTURE <sequence>. */
void dataset_capture_submit_rgb565(const uint8_t *rgb565_data, int image_width, int image_height);

#ifdef __cplusplus
}
#endif
