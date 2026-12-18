#pragma once

#include "model_runner.h"
#include <array>

struct espdl_classifier_config_t {
    size_t class_count;
    int width;
    int height;
    std::array<float, 3> mean;
    std::array<float, 3> std;
};
esp_err_t espdl_classifier_init(const uint8_t *data, size_t size,
                               const espdl_classifier_config_t &config);
esp_err_t espdl_classifier_infer_crop(const uint8_t *rgb565, int width, int height,
                                     const int crop[4], model_result_t *result,
                                     int64_t *inference_us);

// The mapped model payload must remain valid for the lifetime of the backend.
esp_err_t espdl_runner_init(const uint8_t *data, size_t size,
                            size_t class_count, float score_threshold, float nms_iou,
                            bool yolo11_heads = false, int width = 224, int height = 224);
esp_err_t espdl_runner_infer_rgb565(const uint8_t *rgb565, int width, int height,
                                   model_result_t *result, int64_t *inference_us);
