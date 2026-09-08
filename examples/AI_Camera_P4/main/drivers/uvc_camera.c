#include "uvc_camera.h"

#include <stdlib.h>
#include <string.h>

#include "board_config.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"

#define UVC_HOST_TASK_PRIORITY      15
#define UVC_PIPELINE_TASK_PRIORITY  13
#define UVC_TASK_CORE               0
#define UVC_MJPEG_BUFFER_COUNT      2
#define UVC_MJPEG_BUFFER_SIZE       (512 * 1024)
#define UVC_STATS_INTERVAL_MS       5000

typedef struct {
    uint8_t buffer_index;
    size_t data_len;
} uvc_mjpeg_job_t;

static const char *TAG = "uvc_camera";
static QueueHandle_t s_free_mjpeg_buffers;
static QueueHandle_t s_ready_mjpeg_frames;
static uint8_t *s_mjpeg_buffers[UVC_MJPEG_BUFFER_COUNT];
static volatile bool s_camera_connected;
static volatile bool s_format_ready;
static volatile uint32_t s_frames_received;
static volatile uint32_t s_frames_processed;
static volatile uint32_t s_frames_dropped;
static volatile uint32_t s_frames_oversized;
static volatile uint32_t s_driver_underflows;
static uvc_host_stream_config_t s_stream_config;
static uvc_camera_mjpeg_callback_t s_mjpeg_callback;
static void *s_mjpeg_context;

static const char *format_name(enum uvc_host_stream_format format)
{
    switch (format) {
    case UVC_VS_FORMAT_MJPEG: return "MJPEG";
    case UVC_VS_FORMAT_YUY2: return "YUY2";
    default: return "UNKNOWN";
    }
}

static float default_fps(uint32_t interval)
{
    return interval ? 10000000.0f / (float)interval : 0.0f;
}

static void uvc_driver_event_callback(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type != UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        return;
    }
    const uint8_t stream_index = event->device_connected.uvc_stream_index;
    size_t count = event->device_connected.frame_info_num;
    uvc_host_frame_info_t *frames = calloc(count, sizeof(*frames));
    if (!frames || count == 0) {
        free(frames);
        ESP_LOGE(TAG, "UVC device has no frame descriptors");
        return;
    }
    esp_err_t ret = uvc_host_get_frame_list(event->device_connected.dev_addr, stream_index,
                                            (uvc_host_frame_info_t (*)[])frames, &count);
    if (ret != ESP_OK || count == 0) {
        free(frames);
        ESP_LOGE(TAG, "Cannot read UVC frame descriptors");
        return;
    }
    int selected = -1;
    for (size_t i = 0; i < count; i++) {
        ESP_LOGI(TAG, "Format: %s %ux%u @ %.1f FPS", format_name(frames[i].format),
                 frames[i].h_res, frames[i].v_res, default_fps(frames[i].default_interval));
        if (frames[i].format == UVC_VS_FORMAT_MJPEG && frames[i].h_res == BOARD_CAMERA_WIDTH &&
            frames[i].v_res == BOARD_CAMERA_HEIGHT) {
            selected = (int)i;
            break;
        }
    }
    if (selected >= 0) {
        s_stream_config.vs_format.h_res = frames[selected].h_res;
        s_stream_config.vs_format.v_res = frames[selected].v_res;
        s_stream_config.vs_format.fps = 20.0f;
        s_stream_config.vs_format.format = frames[selected].format;
        ESP_LOGI(TAG, "Selected 640x480 MJPEG @ %.1f FPS", s_stream_config.vs_format.fps);
        s_format_ready = true;
    } else {
        ESP_LOGE(TAG, "640x480 MJPEG format not found");
    }
    free(frames);
}

static bool frame_callback(const uvc_host_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    s_frames_received++;

    if (!frame || !frame->data || frame->data_len == 0 ||
        frame->data_len > UVC_MJPEG_BUFFER_SIZE) {
        s_frames_oversized++;
        return true;
    }

    uint8_t buffer_index;
    if (xQueueReceive(s_free_mjpeg_buffers, &buffer_index, 0) != pdPASS) {
        /* Prefer the newest frame. Recycle one queued (older) frame before
         * giving up, while the currently decoded frame remains untouched. */
        uvc_mjpeg_job_t stale_job;
        if (xQueueReceive(s_ready_mjpeg_frames, &stale_job, 0) == pdPASS) {
            xQueueSend(s_free_mjpeg_buffers, &stale_job.buffer_index, 0);
            s_frames_dropped++;
        }
        if (xQueueReceive(s_free_mjpeg_buffers, &buffer_index, 0) != pdPASS) {
            /* The decode/display side is busy. Drop at the application
             * boundary while returning the UVC-owned frame immediately. */
            s_frames_dropped++;
            return true;
        }
    }

    memcpy(s_mjpeg_buffers[buffer_index], frame->data, frame->data_len);
    const uvc_mjpeg_job_t job = {
        .buffer_index = buffer_index,
        .data_len = frame->data_len,
    };
    if (xQueueSend(s_ready_mjpeg_frames, &job, 0) != pdPASS) {
        xQueueSend(s_free_mjpeg_buffers, &buffer_index, 0);
        s_frames_dropped++;
    }

    /* The compressed data now belongs to our staging buffer. Returning true
     * makes the driver recycle its frame before decode, LCD, or OCR work. */
    return true;
}

static void stream_callback(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        s_camera_connected = false;
        s_format_ready = false;
        uvc_host_stream_close(event->device_disconnected.stream_hdl);
    } else if (event->type == UVC_HOST_FRAME_BUFFER_UNDERFLOW) {
        s_driver_underflows++;
        ESP_LOGW(TAG, "UVC frame underflow (%u); input callback missed its deadline",
                 (unsigned)s_driver_underflows);
    }
}

static uvc_host_stream_config_t s_stream_config = {
    .event_cb = stream_callback,
    .frame_cb = frame_callback,
    .user_ctx = NULL,
    .usb = {.vid = UVC_HOST_ANY_VID, .pid = UVC_HOST_ANY_PID, .uvc_stream_index = 0},
    .vs_format = {.format = UVC_VS_FORMAT_DEFAULT},
    .advanced = {
#if CONFIG_SPIRAM
        .number_of_frame_buffers = 3,
        .number_of_urbs = 3,
        .urb_size = 10 * 1024,
        .frame_heap_caps = MALLOC_CAP_SPIRAM,
#else
        .number_of_frame_buffers = 2,
        .number_of_urbs = 2,
        .urb_size = 2 * 1024,
#endif
    },
};

static void usb_host_library_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t flags = 0;
        ESP_ERROR_CHECK(usb_host_lib_handle_events(portMAX_DELAY, &flags));
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void uvc_frame_task(void *arg)
{
    (void)arg;
    TickType_t last_stats_tick = xTaskGetTickCount();
    uint32_t last_received = 0;
    uint32_t last_processed = 0;
    uint32_t last_dropped = 0;
    uint32_t last_oversized = 0;

    while (true) {
        while (!s_format_ready) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        uvc_host_stream_hdl_t stream = NULL;
        if (uvc_host_stream_open(&s_stream_config, pdMS_TO_TICKS(5000), &stream) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        s_camera_connected = true;
        uvc_host_stream_start(stream);
        while (s_camera_connected) {
            uvc_mjpeg_job_t job;
            if (xQueueReceive(s_ready_mjpeg_frames, &job, pdMS_TO_TICKS(1000)) == pdPASS) {
                if (s_stream_config.vs_format.format == UVC_VS_FORMAT_MJPEG && s_mjpeg_callback) {
                    s_mjpeg_callback(s_mjpeg_buffers[job.buffer_index], job.data_len, s_mjpeg_context);
                }
                s_frames_processed++;
                xQueueSend(s_free_mjpeg_buffers, &job.buffer_index, portMAX_DELAY);
            }

            const TickType_t now = xTaskGetTickCount();
            const TickType_t elapsed = now - last_stats_tick;
            if (elapsed >= pdMS_TO_TICKS(UVC_STATS_INTERVAL_MS)) {
                const uint32_t received = s_frames_received;
                const uint32_t processed = s_frames_processed;
                const uint32_t dropped = s_frames_dropped;
                const uint32_t oversized = s_frames_oversized;
                const float seconds = (float)elapsed / (float)configTICK_RATE_HZ;
                ESP_LOGI(TAG,
                         "camera rx=%.1f FPS, pipeline=%.1f FPS, app_drop=%u, oversized=%u, underflow=%u",
                         (received - last_received) / seconds,
                         (processed - last_processed) / seconds,
                         (unsigned)(dropped - last_dropped),
                         (unsigned)(oversized - last_oversized),
                         (unsigned)s_driver_underflows);
                last_received = received;
                last_processed = processed;
                last_dropped = dropped;
                last_oversized = oversized;
                last_stats_tick = now;
            }
        }
        /* A disconnect can leave jobs queued for the old stream. Recycle
         * their staging slots before accepting frames after reconnect. */
        uvc_mjpeg_job_t stale_job;
        while (xQueueReceive(s_ready_mjpeg_frames, &stale_job, 0) == pdPASS) {
            xQueueSend(s_free_mjpeg_buffers, &stale_job.buffer_index, 0);
        }
        if (stream && s_camera_connected) {
            uvc_host_stream_stop(stream);
            uvc_host_stream_close(stream);
        }
    }
}

esp_err_t uvc_camera_start(uvc_camera_mjpeg_callback_t frame_callback_fn, void *context)
{
    if (!frame_callback_fn) {
        return ESP_ERR_INVALID_ARG;
    }
    s_mjpeg_callback = frame_callback_fn;
    s_mjpeg_context = context;
    s_free_mjpeg_buffers = xQueueCreate(UVC_MJPEG_BUFFER_COUNT, sizeof(uint8_t));
    s_ready_mjpeg_frames = xQueueCreate(UVC_MJPEG_BUFFER_COUNT, sizeof(uvc_mjpeg_job_t));
    if (!s_free_mjpeg_buffers || !s_ready_mjpeg_frames) {
        return ESP_ERR_NO_MEM;
    }
    for (uint8_t index = 0; index < UVC_MJPEG_BUFFER_COUNT; index++) {
        s_mjpeg_buffers[index] = heap_caps_malloc(UVC_MJPEG_BUFFER_SIZE,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_mjpeg_buffers[index]) {
            return ESP_ERR_NO_MEM;
        }
        xQueueSend(s_free_mjpeg_buffers, &index, 0);
    }
    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .peripheral_map = (1u << 0),
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "USB host install failed");
    const uvc_host_driver_config_t uvc_cfg = {
        .driver_task_stack_size = 4 * 1024,
        .driver_task_priority = UVC_HOST_TASK_PRIORITY + 1,
        .xCoreID = UVC_TASK_CORE,
        .create_background_task = true,
        .event_cb = uvc_driver_event_callback,
    };
    ESP_RETURN_ON_ERROR(uvc_host_install(&uvc_cfg), TAG, "UVC driver install failed");
    if (xTaskCreatePinnedToCore(usb_host_library_task, "usb_host", 4096, NULL,
                                UVC_HOST_TASK_PRIORITY, NULL, UVC_TASK_CORE) != pdPASS ||
        xTaskCreatePinnedToCore(uvc_frame_task, "uvc_frames", 4096, NULL,
                                UVC_PIPELINE_TASK_PRIORITY, NULL, UVC_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
