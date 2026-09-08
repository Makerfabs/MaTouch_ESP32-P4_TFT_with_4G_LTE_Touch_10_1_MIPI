#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define ROI_CONFIG_COUNT 5

typedef struct {
    int x;
    int y;
    int width;
    int height;
} roi_rect_t;

typedef struct {
    roi_rect_t integer;
    roi_rect_t dial_01;
    roi_rect_t dial_001;
    roi_rect_t dial_0001;
    roi_rect_t dial_00001;
} water_roi_config_t;

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t roi_config_init(void);
esp_err_t roi_config_get(water_roi_config_t *config);
esp_err_t roi_config_save(const water_roi_config_t *config);
esp_err_t roi_config_reset(void);
bool roi_config_validate(const water_roi_config_t *config, int image_width, int image_height);

#ifdef __cplusplus
}
#endif
