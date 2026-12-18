#include "camera_app.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "board/board_config.h"
#include "board/display.h"
#include "drivers/jpeg_codec.h"
#include "drivers/uvc_camera.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "model_runner.h"
#include "overlay_font.h"

namespace {

constexpr char TAG[] = "camera_app";
constexpr size_t kMjpegBufferCount = 2;
constexpr size_t kMjpegMaxBytes = static_cast<size_t>(BOARD_CAMERA_WIDTH) * BOARD_CAMERA_HEIGHT * 2;
constexpr uint32_t kTaskStackBytes = 16 * 1024;

struct FrameMessage {
    uint8_t slot;
    size_t length;
};

struct InferenceFrame {
    int64_t captured_us;
};

struct PublishedResult {
    model_result_t result;
    int64_t captured_us;
    int64_t completed_us;
};

uint8_t *s_mjpeg_buffers[kMjpegBufferCount];
QueueHandle_t s_free_slots;
QueueHandle_t s_ready_frames;
QueueHandle_t s_ai_available;
QueueHandle_t s_ai_frames;
QueueHandle_t s_results;
uint8_t *s_ai_rgb565;

void rotate_rgb565_180(uint8_t *pixels)
{
    // Reverse pixels, keeping the two little-endian bytes of each pixel intact.
    constexpr size_t count = static_cast<size_t>(BOARD_CAMERA_WIDTH) * BOARD_CAMERA_HEIGHT;
    for (size_t i = 0; i < count / 2; ++i) {
        const size_t opposite = count - 1 - i;
        std::swap(pixels[i * 2], pixels[opposite * 2]);
        std::swap(pixels[i * 2 + 1], pixels[opposite * 2 + 1]);
    }
}

void gesture_boxes_to_camera(model_result_t &result)
{
    // Inference uses the upright preview orientation; overlays are drawn on
    // the original camera frame before display.c rotates it by 180 degrees.
    for (size_t i = 0; i < result.count; ++i) {
        auto &box = result.items[i];
        const int x1 = box.x1;
        const int y1 = box.y1;
        box.x1 = BOARD_CAMERA_WIDTH - 1 - box.x2;
        box.y1 = BOARD_CAMERA_HEIGHT - 1 - box.y2;
        box.x2 = BOARD_CAMERA_WIDTH - 1 - x1;
        box.y2 = BOARD_CAMERA_HEIGHT - 1 - y1;
    }
}

void draw_line(uint8_t *pixels, int x0, int y0, int x1, int y1, uint16_t color)
{
    for (int x = x0; x <= x1; ++x) {
        for (int t = -1; t <= 1; ++t) {
            int y = y0 + t;
            if (x >= 0 && x < BOARD_CAMERA_WIDTH && y >= 0 && y < BOARD_CAMERA_HEIGHT) {
                size_t offset = (static_cast<size_t>(y) * BOARD_CAMERA_WIDTH + x) * 2;
                pixels[offset] = static_cast<uint8_t>(color & 0xff);
                pixels[offset + 1] = static_cast<uint8_t>(color >> 8);
            }
        }
    }
}

void draw_label(uint8_t *pixels, int box_right, int box_bottom, int label, float score,
                const char *status_text = nullptr)
{
    constexpr int scale = 2;
    constexpr int advance = 6 * scale;
    constexpr int padding = 3;
    constexpr int height = 7 * scale + padding * 2;
    constexpr int max_characters = (BOARD_CAMERA_WIDTH - padding * 2) / advance;
    char text[max_characters + 1]{};
    // Reserve enough space for the score even when labels are long.
    char score_text[24]{};
    if (!status_text) snprintf(score_text, sizeof(score_text), " %.3f", static_cast<double>(score));
    const size_t score_length = strlen(score_text);
    const char *name = status_text ? status_text : model_runner_label(label);
    const size_t label_length = std::min(strlen(name), static_cast<size_t>(max_characters) - score_length);
    memcpy(text, name, label_length);
    memcpy(text + label_length, score_text, score_length);
    const int text_length = static_cast<int>(label_length + score_length);
    const int width = text_length * advance + padding * 2;
    // Display rotates by 180 degrees: source bottom-right becomes screen
    // top-left. Place the label below that corner so it appears above the box;
    // if the box touches the screen top, place it just inside instead.
    const int left = std::max(0, std::min(BOARD_CAMERA_WIDTH - width, box_right + 1 - width));
    const int top = box_bottom + 2 + height <= BOARD_CAMERA_HEIGHT ? box_bottom + 2 :
                    std::max(0, box_bottom - height - 2);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            bool foreground = false;
            // Display rotates the camera image by 180 degrees. Counter-rotate
            // the glyphs inside this label so screen text stays upright.
            const int tx = width - 1 - x - padding;
            const int ty = height - 1 - y - padding;
            if (tx >= 0 && ty >= 0 && ty < 7 * scale && tx < text_length * advance) {
                const int column = (tx % advance) / scale;
                if (column < 5) {
                    foreground = (overlay_glyph(text[tx / advance])[column] & (1u << (ty / scale))) != 0;
                }
            }
            const size_t offset = (static_cast<size_t>(top + y) * BOARD_CAMERA_WIDTH + left + x) * 2;
            // White on black is readable against camera images and all box colors.
            pixels[offset] = foreground ? 0xff : 0;
            pixels[offset + 1] = foreground ? 0xff : 0;
        }
    }
}

void draw_box(uint8_t *pixels, const model_detection_t &detection)
{
    int x1 = std::max(0, std::min(BOARD_CAMERA_WIDTH - 1, detection.x1));
    int y1 = std::max(0, std::min(BOARD_CAMERA_HEIGHT - 1, detection.y1));
    int x2 = std::max(0, std::min(BOARD_CAMERA_WIDTH - 1, detection.x2));
    int y2 = std::max(0, std::min(BOARD_CAMERA_HEIGHT - 1, detection.y2));
    if (x2 <= x1 || y2 <= y1) return;
    uint16_t color = detection.label % 3 == 0 ? 0x07e0 : detection.label % 3 == 1 ? 0xf800 : 0x001f;
    draw_line(pixels, x1, y1, x2, y1, color);
    draw_line(pixels, x1, y2, x2, y2, color);
    for (int y = y1; y <= y2; ++y) {
        for (int t = -1; t <= 1; ++t) {
            for (int x : {x1 + t, x2 + t}) {
                if (x >= 0 && x < BOARD_CAMERA_WIDTH) {
                    size_t offset = (static_cast<size_t>(y) * BOARD_CAMERA_WIDTH + x) * 2;
                    pixels[offset] = static_cast<uint8_t>(color & 0xff);
                    pixels[offset + 1] = static_cast<uint8_t>(color >> 8);
                }
            }
        }
    }
    draw_label(pixels, x2, y2, detection.label, detection.score);
}

void report_result(const model_result_t &result, int64_t inference_us, uint32_t frame_number)
{
    if (frame_number % 5 != 0) return;
    if (model_runner_is_classifier()) {
        if (model_runner_is_hand_gesture() && result.count == 0) ESP_LOGI(TAG, "No hand detected (classifier skipped)");
        for (size_t i = 0; i < result.count; ++i) {
            const auto &item = result.items[i];
            ESP_LOGI(TAG, "%s=%s score=%.4f", model_runner_is_hand_gesture() ? "gesture" : "class",
                     model_runner_label(item.label), item.score);
        }
        ESP_LOGI(TAG, "classification inference=%.2f ms", inference_us / 1000.0);
        return;
    }
    ESP_LOGI(TAG, "detections=%u inference=%.2f ms",
             static_cast<unsigned>(result.count), inference_us / 1000.0);
    for (size_t i = 0; i < result.count; ++i) {
        const auto &item = result.items[i];
        ESP_LOGI(TAG, "  %s %.3f box=[%d,%d,%d,%d]", model_runner_label(item.label),
                 item.score, item.x1, item.y1, item.x2, item.y2);
    }
}

void inference_task(void *)
{
    const bool upright_gesture = model_runner_needs_upright_input();
    if (upright_gesture) {
        ESP_LOGI(TAG, "AI input: rotation=180 (matches preview), boxes mapped to camera");
    }
    uint32_t frame_number = 0;
    int64_t interval_start = esp_timer_get_time();
    uint32_t interval_frames = 0;
    while (true) {
        InferenceFrame frame{};
        if (xQueueReceive(s_ai_frames, &frame, portMAX_DELAY) != pdPASS) continue;
        PublishedResult published{};
        published.captured_us = frame.captured_us;
        int64_t inference_us = 0;
        const int64_t start = esp_timer_get_time();
        // This task exclusively owns the snapshot until it returns the token.
        // Rotate both detector and classifier input together, without another
        // frame allocation or any change to the preview buffer.
        if (upright_gesture) rotate_rgb565_180(s_ai_rgb565);
        esp_err_t ret = model_runner_infer_rgb565(s_ai_rgb565, BOARD_CAMERA_WIDTH,
                                                 BOARD_CAMERA_HEIGHT, &published.result,
                                                 &inference_us);
        if (ret == ESP_OK) {
            if (upright_gesture) gesture_boxes_to_camera(published.result);
            published.completed_us = esp_timer_get_time();
            xQueueOverwrite(s_results, &published);
            report_result(published.result, inference_us, frame_number++);
            interval_frames++;
        } else {
            ESP_LOGW(TAG, "Inference failed: %s", esp_err_to_name(ret));
        }
        // Only the inference task reads this snapshot; preview may overwrite it
        // after receiving this token, never while inference is in progress.
        uint8_t token = 1;
        xQueueSend(s_ai_available, &token, 0);
        const int64_t now = esp_timer_get_time();
        if (now - interval_start >= 2000000) {
            ESP_LOGI(TAG, "AI FPS=%.2f Invoke=%.1f ms total=%.1f ms",
                     interval_frames * 1000000.0 / (now - interval_start),
                     inference_us / 1000.0, (now - start) / 1000.0);
            interval_start = now;
            interval_frames = 0;
        }
        // Give the idle task time even if frames are continuously available.
        vTaskDelay(1);
    }
}

void preview_task(void *)
{
    int64_t interval_start = esp_timer_get_time();
    uint32_t interval_frames = 0;
    uint32_t measured_frames = 0;
    int64_t decode_total = 0, display_total = 0;
    while (true) {
        FrameMessage frame{};
        if (xQueueReceive(s_ready_frames, &frame, portMAX_DELAY) != pdPASS) continue;

        // Discard older queued frames instead of building camera latency.
        FrameMessage newer{};
        while (xQueueReceive(s_ready_frames, &newer, 0) == pdPASS) {
            xQueueSend(s_free_slots, &frame.slot, 0);
            frame = newer;
        }

        uint8_t *rgb565 = nullptr;
        size_t rgb565_length = 0;
        const int64_t decode_start = esp_timer_get_time();
        esp_err_t ret = jpeg_codec_decode_mjpeg(s_mjpeg_buffers[frame.slot], frame.length,
                                                 &rgb565, &rgb565_length);
        const int64_t decoded_us = esp_timer_get_time();
        xQueueSend(s_free_slots, &frame.slot, 0);
        if (ret == ESP_OK && rgb565_length >= kMjpegMaxBytes) {
            uint8_t token;
            if (xQueueReceive(s_ai_available, &token, 0) == pdPASS) {
                // Snapshot BEFORE drawing boxes so overlays never enter the model.
                memcpy(s_ai_rgb565, rgb565, kMjpegMaxBytes);
                InferenceFrame ai_frame{decoded_us};
                if (xQueueSend(s_ai_frames, &ai_frame, 0) != pdPASS) {
                    xQueueSend(s_ai_available, &token, 0);
                }
            }
            PublishedResult latest{};
            if (xQueuePeek(s_results, &latest, 0) == pdPASS &&
                esp_timer_get_time() - latest.completed_us < 2000000) {
                if (model_runner_is_hand_gesture()) {
                    if (latest.result.count == 0) {
                        draw_label(rgb565, BOARD_CAMERA_WIDTH - 1, BOARD_CAMERA_HEIGHT - 1,
                                   0, 0.0f, "No hand detected");
                    }
                    for (size_t i = 0; i < latest.result.count; ++i) draw_box(rgb565, latest.result.items[i]);
                } else if (model_runner_is_classifier() && latest.result.count > 0) {
                    const auto &item = latest.result.items[0];
                    draw_label(rgb565, BOARD_CAMERA_WIDTH - 1, BOARD_CAMERA_HEIGHT - 1, item.label, item.score);
                } else {
                    for (size_t i = 0; i < latest.result.count; ++i) draw_box(rgb565, latest.result.items[i]);
                }
            }
            const int64_t display_start = esp_timer_get_time();
            ret = display_draw_rgb565(rgb565, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
            display_total += esp_timer_get_time() - display_start;
            decode_total += decoded_us - decode_start;
            measured_frames++;
            if (ret == ESP_OK) interval_frames++;
        } else if (ret == ESP_OK) {
            ret = ESP_ERR_INVALID_SIZE;
        }
        if (ret != ESP_OK) ESP_LOGW(TAG, "Frame pipeline failed: %s", esp_err_to_name(ret));
        int64_t now = esp_timer_get_time();
        if (now - interval_start >= 2000000) {
            const double divisor = measured_frames ? measured_frames * 1000.0 : 1.0;
            ESP_LOGI(TAG, "Preview FPS=%.2f decode=%.1f ms display=%.1f ms; PSRAM free=%u",
                     interval_frames * 1000000.0 / (now - interval_start),
                     decode_total / divisor, display_total / divisor,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            interval_frames = 0;
            measured_frames = 0;
            decode_total = display_total = 0;
            interval_start = now;
        }
    }
}

esp_err_t pipeline_init()
{
    s_free_slots = xQueueCreate(kMjpegBufferCount, sizeof(uint8_t));
    s_ready_frames = xQueueCreate(kMjpegBufferCount, sizeof(FrameMessage));
    s_ai_available = xQueueCreate(1, sizeof(uint8_t));
    s_ai_frames = xQueueCreate(1, sizeof(InferenceFrame));
    s_results = xQueueCreate(1, sizeof(PublishedResult));
    if (!s_free_slots || !s_ready_frames || !s_ai_available || !s_ai_frames || !s_results)
        return ESP_ERR_NO_MEM;
    for (uint8_t i = 0; i < kMjpegBufferCount; ++i) {
        s_mjpeg_buffers[i] = static_cast<uint8_t *>(heap_caps_aligned_alloc(
            64, kMjpegMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_mjpeg_buffers[i]) return ESP_ERR_NO_MEM;
        xQueueSend(s_free_slots, &i, portMAX_DELAY);
    }
    // Reuse the memory saved by removing the third full-size MJPEG slot.
    s_ai_rgb565 = static_cast<uint8_t *>(heap_caps_aligned_alloc(
        64, kMjpegMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_ai_rgb565) return ESP_ERR_NO_MEM;
    uint8_t token = 1;
    xQueueSend(s_ai_available, &token, 0);
    if (xTaskCreatePinnedToCore(inference_task, "ai_inference", kTaskStackBytes,
                                nullptr, 4, nullptr, 1) != pdPASS)
        return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(preview_task, "camera_preview", kTaskStackBytes,
                                nullptr, 5, nullptr, 0) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

void on_mjpeg_frame(const uint8_t *data, size_t length, void *)
{
    if (length > kMjpegMaxBytes) return;
    uint8_t slot;
    if (xQueueReceive(s_free_slots, &slot, 0) != pdPASS) {
        FrameMessage discarded{};
        if (xQueueReceive(s_ready_frames, &discarded, 0) != pdPASS) return;
        slot = discarded.slot;
    }
    memcpy(s_mjpeg_buffers[slot], data, length);
    FrameMessage frame{slot, length};
    if (xQueueSend(s_ready_frames, &frame, 0) != pdPASS) xQueueSend(s_free_slots, &slot, 0);
}

}  // namespace

extern "C" esp_err_t camera_app_start(void)
{
    ESP_RETURN_ON_ERROR(display_init(), TAG, "Display initialization failed");
    ESP_RETURN_ON_ERROR(jpeg_codec_init(BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT), TAG,
                        "JPEG decoder initialization failed");
    ESP_RETURN_ON_ERROR(model_runner_init(), TAG, "Model initialization failed");
    ESP_RETURN_ON_ERROR(pipeline_init(), TAG, "Frame pipeline initialization failed");
    ESP_LOGI(TAG, "Waiting for a USB UVC camera (%dx%d MJPEG)", BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
    return uvc_camera_start(on_mjpeg_frame, nullptr);
}
