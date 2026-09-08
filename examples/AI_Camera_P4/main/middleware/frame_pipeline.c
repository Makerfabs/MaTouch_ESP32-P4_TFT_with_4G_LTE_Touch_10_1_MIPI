#include "frame_pipeline.h"

#include "app/app_mode.h"
#include "board/board_config.h"
#include "board/display.h"
#include "drivers/jpeg_codec.h"
#include "esp_log.h"

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
#include "app/dataset_capture.h"
#else
#include <string.h>

#include "app/local_meter_ocr.h"
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
#include "app/roi_calibration.h"
#endif
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define OCR_INTERVAL_US       (2 * 1000 * 1000)
#define OCR_TASK_STACK_SIZE   8192
#define OCR_TASK_PRIORITY     5
#define OCR_TASK_CORE         1
#define OCR_DISPLAY_STABLE_FRAME_COUNT 3

static uint8_t *s_ocr_roi_buffer;
static int s_ocr_roi_width;
static int s_ocr_roi_height;
static SemaphoreHandle_t s_ocr_job_ready;
static SemaphoreHandle_t s_ocr_buffer_free;
static int64_t s_last_ocr_submit_us;
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
#define OCR_READING_LENGTH LOCAL_METER_READING_LENGTH
#define OCR_DISPLAY_CONFIDENCE_THRESHOLD 0.85f
#else
#define OCR_READING_LENGTH LOCAL_METER_OCR_DIGIT_COUNT
#define OCR_DISPLAY_CONFIDENCE_THRESHOLD 0.91f
#endif

static char s_display_candidate[OCR_READING_LENGTH + 1];
static int s_display_candidate_count;

static void log_ocr_result(const local_meter_ocr_result_t *result)
{
    ESP_LOGI("frame_pipeline",
             "OCR reading=%s no_target=%s average_confidence=%.3f "
             "digits=[%d %.3f] [%d %.3f] [%d %.3f] [%d %.3f] [%d %.3f]",
             result->no_target ? "NO_TARGET" : result->reading,
             result->no_target ? "yes" : "no",
             result->average_confidence,
             result->digits[0], result->digit_confidence[0],
             result->digits[1], result->digit_confidence[1],
             result->digits[2], result->digit_confidence[2],
             result->digits[3], result->digit_confidence[3],
             result->digits[4], result->digit_confidence[4]);
}

static bool has_displayable_ocr_reading(const local_meter_ocr_result_t *result)
{
    if (result->no_target) {
        return false;
    }
    for (int position = 0; position < LOCAL_METER_OCR_DIGIT_COUNT; position++) {
        if (result->digit_confidence[position] <= OCR_DISPLAY_CONFIDENCE_THRESHOLD) {
            return false;
        }
    }
    return true;
}

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
static void log_water_result(const local_water_meter_result_t *result)
{
    ESP_LOGI("frame_pipeline",
             "water reading=%s unreadable=%s confidence=%.3f dials=[%d %.3f] [%d %.3f] [%d %.3f] [%d %.3f]",
             result->unreadable ? "UNREADABLE" : result->reading,
             result->unreadable ? "yes" : "no", result->average_confidence,
             result->dials[0], result->dial_confidence[0], result->dials[1], result->dial_confidence[1],
             result->dials[2], result->dial_confidence[2], result->dials[3], result->dial_confidence[3]);
}

static bool has_displayable_water_reading(const local_water_meter_result_t *result)
{
    if (result->unreadable) return false;
    for (int position = 0; position < LOCAL_METER_OCR_DIGIT_COUNT; position++) {
        if (result->integer.digit_confidence[position] <= OCR_DISPLAY_CONFIDENCE_THRESHOLD) return false;
    }
    for (int position = 0; position < LOCAL_METER_DIAL_COUNT; position++) {
        if (result->dial_confidence[position] <= OCR_DISPLAY_CONFIDENCE_THRESHOLD) return false;
    }
    return true;
}

static void update_water_display_reading(const local_water_meter_result_t *result)
{
    if (!has_displayable_water_reading(result)) {
        s_display_candidate[0] = '\0';
        s_display_candidate_count = 0;
        display_clear_ocr_reading();
        return;
    }
    if (strcmp(s_display_candidate, result->reading) == 0) {
        if (s_display_candidate_count < OCR_DISPLAY_STABLE_FRAME_COUNT) s_display_candidate_count++;
    } else {
        memcpy(s_display_candidate, result->reading, sizeof(s_display_candidate));
        s_display_candidate_count = 1;
    }
    if (s_display_candidate_count >= OCR_DISPLAY_STABLE_FRAME_COUNT) {
        display_set_water_reading(s_display_candidate);
    } else {
        display_clear_ocr_reading();
    }
}
#endif

static void update_display_reading(const local_meter_ocr_result_t *result)
{
    if (!has_displayable_ocr_reading(result)) {
        s_display_candidate[0] = '\0';
        s_display_candidate_count = 0;
        display_clear_ocr_reading();
        return;
    }

    if (strcmp(s_display_candidate, result->reading) == 0) {
        if (s_display_candidate_count < OCR_DISPLAY_STABLE_FRAME_COUNT) {
            s_display_candidate_count++;
        }
    } else {
        memcpy(s_display_candidate, result->reading, sizeof(s_display_candidate));
        s_display_candidate_count = 1;
    }

    if (s_display_candidate_count >= OCR_DISPLAY_STABLE_FRAME_COUNT) {
        display_set_ocr_reading(s_display_candidate);
    } else {
        display_clear_ocr_reading();
    }
}

static void ocr_task(void *context)
{
    (void)context;
    while (true) {
        xSemaphoreTake(s_ocr_job_ready, portMAX_DELAY);
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
        local_water_meter_result_t result;
        esp_err_t ret = local_meter_ocr_recognize_water_rgb565(s_ocr_roi_buffer,
                                                                s_ocr_roi_width,
                                                                s_ocr_roi_height,
                                                                &result);
#else
        local_meter_ocr_result_t result;
        esp_err_t ret = local_meter_ocr_recognize_roi_rgb565(s_ocr_roi_buffer,
                                                              s_ocr_roi_width,
                                                              s_ocr_roi_height,
                                                              &result);
#endif
        if (ret == ESP_OK) {
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
            log_water_result(&result);
            update_water_display_reading(&result);
#else
            log_ocr_result(&result);
            update_display_reading(&result);
#endif
        } else {
            ESP_LOGW("frame_pipeline", "OCR failed: %s", esp_err_to_name(ret));
            s_display_candidate[0] = '\0';
            s_display_candidate_count = 0;
            display_clear_ocr_reading();
        }
        xSemaphoreGive(s_ocr_buffer_free);
    }
}

esp_err_t frame_pipeline_init(void)
{
    s_ocr_roi_width = BOARD_DIGIT_ROI_WIDTH;
    s_ocr_roi_height = BOARD_DIGIT_ROI_HEIGHT;
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    s_ocr_roi_width = BOARD_CAMERA_WIDTH;
    s_ocr_roi_height = BOARD_CAMERA_HEIGHT;
#endif
    if (s_ocr_roi_width <= 1 || s_ocr_roi_height <= 1 ||
        s_ocr_roi_width > BOARD_CAMERA_WIDTH || s_ocr_roi_height > BOARD_CAMERA_HEIGHT) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t buffer_size = (size_t)s_ocr_roi_width * s_ocr_roi_height * 2;
    /* The UVC callback hands one immutable image to the OCR task at a time. */
    s_ocr_roi_buffer = heap_caps_aligned_alloc(16,
                                               buffer_size,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ocr_roi_buffer) {
        return ESP_ERR_NO_MEM;
    }
    s_ocr_job_ready = xSemaphoreCreateBinary();
    s_ocr_buffer_free = xSemaphoreCreateBinary();
    if (!s_ocr_job_ready || !s_ocr_buffer_free) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_ocr_buffer_free);
    if (xTaskCreatePinnedToCore(ocr_task, "digit_ocr", OCR_TASK_STACK_SIZE, NULL,
                                OCR_TASK_PRIORITY, NULL, OCR_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI("frame_pipeline", "OCR worker ready: ROI=%dx%d buffer=%u bytes",
             s_ocr_roi_width, s_ocr_roi_height, (unsigned)buffer_size);
    return ESP_OK;
}

static void submit_ocr_job(const uint8_t *rgb565)
{
    int64_t now_us = esp_timer_get_time();
    if (now_us - s_last_ocr_submit_us < OCR_INTERVAL_US ||
        xSemaphoreTake(s_ocr_buffer_free, 0) != pdTRUE) {
        return;
    }
    for (int y = 0; y < s_ocr_roi_height; y++) {
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
        const uint8_t *source = rgb565 + (size_t)y * BOARD_CAMERA_WIDTH * 2;
#else
        const uint8_t *source = rgb565 + ((size_t)(BOARD_DIGIT_ROI_Y + y) * BOARD_CAMERA_WIDTH +
                                           BOARD_DIGIT_ROI_X) * 2;
#endif
#if BOARD_CAMERA_IMAGE_ROTATE_180
        uint8_t *destination = s_ocr_roi_buffer +
                               (size_t)(s_ocr_roi_height - 1 - y) * s_ocr_roi_width * 2;
        for (int x = 0; x < s_ocr_roi_width; x++) {
            destination[(s_ocr_roi_width - 1 - x) * 2] = source[x * 2];
            destination[(s_ocr_roi_width - 1 - x) * 2 + 1] = source[x * 2 + 1];
        }
#else
        memcpy(s_ocr_roi_buffer + (size_t)y * s_ocr_roi_width * 2,
               source, (size_t)s_ocr_roi_width * 2);
#endif
    }
    s_last_ocr_submit_us = now_us;
    xSemaphoreGive(s_ocr_job_ready);
}
#endif

void frame_pipeline_on_mjpeg(const uint8_t *data, size_t data_len, void *context)
{
    (void)context;
    uint8_t *rgb565 = NULL;
    size_t rgb565_len = 0;
    esp_err_t ret = jpeg_codec_decode_mjpeg(data, data_len, &rgb565, &rgb565_len);
    if (ret != ESP_OK || rgb565_len < (size_t)BOARD_CAMERA_WIDTH * BOARD_CAMERA_HEIGHT * 2) {
        ESP_LOGW("frame_pipeline", "MJPEG decode failed: %s", esp_err_to_name(ret));
        return;
    }

    ret = display_draw_rgb565(rgb565, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
    if (ret != ESP_OK) {
        ESP_LOGW("frame_pipeline", "LCD draw failed: %s", esp_err_to_name(ret));
    }
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
    dataset_capture_submit_rgb565(rgb565, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
#else
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    roi_calibration_submit_rgb565(rgb565, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
#endif
    submit_ocr_job(rgb565);
#endif
}
