#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t jpeg_codec_init(int image_width, int image_height);
esp_err_t jpeg_codec_decode_mjpeg(const uint8_t *jpeg, size_t jpeg_len,
                                  uint8_t **rgb565, size_t *rgb565_len);

#ifdef __cplusplus
}
#endif
