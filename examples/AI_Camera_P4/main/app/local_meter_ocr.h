#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define LOCAL_METER_OCR_DIGIT_COUNT 5
#define LOCAL_METER_DIAL_COUNT 4
#define LOCAL_METER_READING_LENGTH (LOCAL_METER_OCR_DIGIT_COUNT + 1 + LOCAL_METER_DIAL_COUNT)

typedef struct {
    char reading[LOCAL_METER_OCR_DIGIT_COUNT + 1];
    int digits[LOCAL_METER_OCR_DIGIT_COUNT];
    float digit_confidence[LOCAL_METER_OCR_DIGIT_COUNT];
    float average_confidence;
    bool no_target;
} local_meter_ocr_result_t;

typedef struct {
    char reading[LOCAL_METER_READING_LENGTH + 1];
    local_meter_ocr_result_t integer;
    int dials[LOCAL_METER_DIAL_COUNT];
    float dial_confidence[LOCAL_METER_DIAL_COUNT];
    float average_confidence;
    bool unreadable;
} local_water_meter_result_t;

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t local_meter_ocr_init(void);
esp_err_t local_meter_ocr_recognize_roi_rgb565(const uint8_t *roi_rgb565_data,
                                                int roi_width,
                                                int roi_height,
                                                local_meter_ocr_result_t *result);
esp_err_t local_meter_ocr_recognize_water_rgb565(const uint8_t *rgb565_data,
                                                  int image_width,
                                                  int image_height,
                                                  local_water_meter_result_t *result);

#ifdef __cplusplus
}
#endif
