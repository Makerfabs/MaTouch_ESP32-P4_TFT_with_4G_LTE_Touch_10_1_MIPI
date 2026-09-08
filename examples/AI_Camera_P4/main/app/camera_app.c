#include "camera_app.h"

#include "esp_check.h"
#include "board/board_config.h"
#include "board/display.h"
#include "drivers/jpeg_codec.h"
#include "drivers/uvc_camera.h"
#include "middleware/frame_pipeline.h"
#include "app_mode.h"

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
#include "dataset_capture.h"
#else
#include "local_meter_ocr.h"
#include "roi_config.h"
#include "roi_calibration.h"
#endif

esp_err_t camera_app_start(void)
{
    ESP_RETURN_ON_ERROR(display_init(), "camera_app", "Display init failed");
    ESP_RETURN_ON_ERROR(jpeg_codec_init(BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT), "camera_app", "JPEG decoder init failed");
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
    ESP_RETURN_ON_ERROR(dataset_capture_init(), "camera_app", "Dataset capture init failed");
#else
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    ESP_RETURN_ON_ERROR(roi_config_init(), "camera_app", "ROI config init failed");
#endif
    ESP_RETURN_ON_ERROR(local_meter_ocr_init(), "camera_app", "Digit OCR init failed");
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    ESP_RETURN_ON_ERROR(roi_calibration_init(), "camera_app", "ROI calibration init failed");
#endif
    ESP_RETURN_ON_ERROR(frame_pipeline_init(), "camera_app", "OCR pipeline init failed");
#endif
    return uvc_camera_start(frame_pipeline_on_mjpeg, NULL);
}
