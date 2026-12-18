#include "uvc_camera.h"

#include <stdlib.h>

#include "board_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"

#define UVC_FRAME_QUEUE_LENGTH 3
#define UVC_HOST_TASK_PRIORITY 15
#define UVC_PREVIEW_FPS 15.0f
#define UVC_NUMBER_OF_URBS 6
#define UVC_URB_SIZE (16 * 1024)

static const char *TAG = "uvc_camera";
static QueueHandle_t s_frame_queue;
static volatile bool s_camera_connected;
static volatile bool s_format_ready;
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
            if (selected < 0) selected = (int)i;
        }
    }
    if (selected >= 0) {
        s_stream_config.vs_format.h_res = frames[selected].h_res;
        s_stream_config.vs_format.v_res = frames[selected].v_res;
        s_stream_config.vs_format.fps = UVC_PREVIEW_FPS;
        s_stream_config.vs_format.format = frames[selected].format;
        ESP_LOGI(TAG, "Selected %ux%u MJPEG @ %.1f FPS",
                 frames[selected].h_res,
                 frames[selected].v_res,
                 s_stream_config.vs_format.fps);
        s_format_ready = true;
    } else {
        ESP_LOGE(TAG, "%dx%d MJPEG format not found; see all camera modes above. No larger-mode fallback.",
                 BOARD_CAMERA_WIDTH,
                 BOARD_CAMERA_HEIGHT);
    }
    free(frames);
}

static bool frame_callback(const uvc_host_frame_t *frame, void *user_ctx)
{
    QueueHandle_t queue = *(QueueHandle_t *)user_ctx;
    return xQueueSend(queue, &frame, 0) != pdPASS;
}

static void stream_callback(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        s_camera_connected = false;
        s_format_ready = false;
        uvc_host_stream_close(event->device_disconnected.stream_hdl);
    } else if (event->type == UVC_HOST_FRAME_BUFFER_UNDERFLOW) {
        ESP_LOGW(TAG, "UVC frame underflow; pipeline too slow");
    }
}

static uvc_host_stream_config_t s_stream_config = {
    .event_cb = stream_callback,
    .frame_cb = frame_callback,
    .user_ctx = &s_frame_queue,
    .usb = {.vid = UVC_HOST_ANY_VID, .pid = UVC_HOST_ANY_PID, .uvc_stream_index = 0},
    .vs_format = {.format = UVC_VS_FORMAT_DEFAULT},
    .advanced = {
#if CONFIG_SPIRAM
        .number_of_frame_buffers = 3,
        .number_of_urbs = UVC_NUMBER_OF_URBS,
        .urb_size = UVC_URB_SIZE,
        .frame_heap_caps = MALLOC_CAP_SPIRAM,
#else
        .number_of_frame_buffers = 2,
        .number_of_urbs = UVC_NUMBER_OF_URBS,
        .urb_size = UVC_URB_SIZE,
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
            uvc_host_frame_t *frame = NULL;
            if (xQueueReceive(s_frame_queue, &frame, pdMS_TO_TICKS(1000)) == pdPASS) {
                if (s_stream_config.vs_format.format == UVC_VS_FORMAT_MJPEG && s_mjpeg_callback) {
                    s_mjpeg_callback(frame->data, frame->data_len, s_mjpeg_context);
                }
                uvc_host_frame_return(stream, frame);
            }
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
    s_frame_queue = xQueueCreate(UVC_FRAME_QUEUE_LENGTH, sizeof(uvc_host_frame_t *));
    if (!s_frame_queue) {
        return ESP_ERR_NO_MEM;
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
        .xCoreID = tskNO_AFFINITY,
        .create_background_task = true,
        .event_cb = uvc_driver_event_callback,
    };
    ESP_RETURN_ON_ERROR(uvc_host_install(&uvc_cfg), TAG, "UVC driver install failed");
    if (xTaskCreate(usb_host_library_task, "usb_host", 4096, NULL, UVC_HOST_TASK_PRIORITY, NULL) != pdPASS ||
        xTaskCreate(uvc_frame_task, "uvc_frames", 4096, NULL, UVC_HOST_TASK_PRIORITY - 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
