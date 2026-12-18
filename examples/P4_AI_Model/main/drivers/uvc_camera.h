#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*uvc_camera_mjpeg_callback_t)(const uint8_t *data, size_t data_len, void *context);

esp_err_t uvc_camera_start(uvc_camera_mjpeg_callback_t frame_callback, void *context);

#ifdef __cplusplus
}
#endif
