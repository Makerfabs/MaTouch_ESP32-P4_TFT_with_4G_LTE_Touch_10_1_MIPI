#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    int x1;
    int y1;
    int x2;
    int y2;
    int label;
    float score;
} model_detection_t;

typedef struct {
    model_detection_t items[20];
    size_t count;
} model_result_t;

esp_err_t model_runner_init(void);
esp_err_t model_runner_infer_rgb565(const uint8_t *rgb565, int width, int height,
                                    model_result_t *result, int64_t *inference_us);
const char *model_runner_label(int index);
int model_runner_is_classifier(void);
int model_runner_is_hand_gesture(void);
// Match the current 180-degree display orientation for gestures and digits.
int model_runner_needs_upright_input(void);
