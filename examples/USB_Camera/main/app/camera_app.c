#include "camera_app.h"

#include <string.h>

#include "board/board_config.h"
#include "board/display.h"
#include "drivers/jpeg_codec.h"
#include "drivers/uvc_camera.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "camera_app";

#define PREVIEW_MJPEG_BUFFER_COUNT 3
#define PREVIEW_MJPEG_MAX_BYTES ((size_t)BOARD_CAMERA_WIDTH * BOARD_CAMERA_HEIGHT * 2)
#define PREVIEW_TASK_STACK_SIZE 6144
#define PREVIEW_TASK_PRIORITY 5

typedef struct {
    uint8_t slot;
    size_t data_len;
} preview_frame_t;

static uint8_t *s_mjpeg_buffers[PREVIEW_MJPEG_BUFFER_COUNT];
static QueueHandle_t s_free_slots;
static QueueHandle_t s_ready_frames;

static void preview_task(void *context)
{
    (void)context;
    while (true) {
        preview_frame_t frame;
        xQueueReceive(s_ready_frames, &frame, portMAX_DELAY);

        uint8_t *rgb565 = NULL;
        size_t rgb565_len = 0;
        esp_err_t ret = jpeg_codec_decode_mjpeg(s_mjpeg_buffers[frame.slot],
                                                 frame.data_len,
                                                 &rgb565,
                                                 &rgb565_len);
        if (ret != ESP_OK || rgb565_len < (size_t)BOARD_CAMERA_WIDTH * BOARD_CAMERA_HEIGHT * 2) {
            ESP_LOGW(TAG, "MJPEG decode failed: %s", esp_err_to_name(ret));
        } else {
            ret = display_draw_rgb565(rgb565, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "LCD draw failed: %s", esp_err_to_name(ret));
            }
        }

        xQueueSend(s_free_slots, &frame.slot, portMAX_DELAY);
    }
}

static esp_err_t preview_pipeline_init(void)
{
    s_free_slots = xQueueCreate(PREVIEW_MJPEG_BUFFER_COUNT, sizeof(uint8_t));
    s_ready_frames = xQueueCreate(PREVIEW_MJPEG_BUFFER_COUNT, sizeof(preview_frame_t));
    if (!s_free_slots || !s_ready_frames) {
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t slot = 0; slot < PREVIEW_MJPEG_BUFFER_COUNT; slot++) {
        s_mjpeg_buffers[slot] = heap_caps_aligned_alloc(64,
                                                         PREVIEW_MJPEG_MAX_BYTES,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_mjpeg_buffers[slot]) {
            return ESP_ERR_NO_MEM;
        }
        xQueueSend(s_free_slots, &slot, portMAX_DELAY);
    }

    if (xTaskCreate(preview_task, "preview", PREVIEW_TASK_STACK_SIZE, NULL,
                    PREVIEW_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void preview_on_mjpeg(const uint8_t *data, size_t data_len, void *context)
{
    (void)context;
    if (data_len > PREVIEW_MJPEG_MAX_BYTES) {
        ESP_LOGW(TAG, "MJPEG frame too large: %u bytes", (unsigned)data_len);
        return;
    }

    uint8_t slot;
    if (xQueueReceive(s_free_slots, &slot, 0) != pdPASS) {
        return;
    }

    memcpy(s_mjpeg_buffers[slot], data, data_len);
    const preview_frame_t frame = {
        .slot = slot,
        .data_len = data_len,
    };
    if (xQueueSend(s_ready_frames, &frame, 0) != pdPASS) {
        xQueueSend(s_free_slots, &slot, 0);
    }
}

esp_err_t camera_app_start(void)
{
    ESP_RETURN_ON_ERROR(display_init(), "camera_app", "Display init failed");
    ESP_RETURN_ON_ERROR(jpeg_codec_init(BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT), "camera_app", "JPEG decoder init failed");
    ESP_RETURN_ON_ERROR(preview_pipeline_init(), "camera_app", "Preview pipeline init failed");
    return uvc_camera_start(preview_on_mjpeg, NULL);
}
