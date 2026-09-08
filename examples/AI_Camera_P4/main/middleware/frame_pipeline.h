#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t frame_pipeline_init(void);
void frame_pipeline_on_mjpeg(const uint8_t *data, size_t data_len, void *context);
