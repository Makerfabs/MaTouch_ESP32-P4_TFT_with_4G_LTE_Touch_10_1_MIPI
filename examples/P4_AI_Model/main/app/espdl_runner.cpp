#include "espdl_runner.h"

#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "dl_detect_espdet_postprocessor.hpp"
#include "dl_detect_yolo11_postprocessor.hpp"
#include "dl_image_preprocessor.hpp"
#include "dl_model_base.hpp"
#include "esp_log.h"
#include "esp_timer.h"

namespace {
constexpr char TAG[] = "espdl_runner";
size_t s_class_count;
std::unique_ptr<dl::Model> s_model;
std::unique_ptr<dl::image::ImagePreprocessor> s_preprocessor;
std::unique_ptr<dl::detect::DetectPostprocessor> s_postprocessor;
} // namespace

esp_err_t espdl_runner_init(const uint8_t *data, size_t size,
                            size_t class_count, float score_threshold, float nms_iou,
                            bool yolo11_heads, int width, int height)
{
    if (s_model) return ESP_ERR_INVALID_STATE;
    if (!data || size < 24 || class_count == 0 || class_count >= 64 ||
        width < 32 || width > 640 || height < 32 || height > 640 ||
        width % 32 || height % 32 ||
        !(score_threshold > 0 && score_threshold < 1 && nms_iou > 0 && nms_iou < 1) ||
        reinterpret_cast<uintptr_t>(data) % 16 != 0 ||
        memcmp(data, "EDL2", 4) != 0) return ESP_ERR_INVALID_ARG;
    uint32_t mode, payload_size;
    memcpy(&mode, data + 4, sizeof(mode));
    memcpy(&payload_size, data + 8, sizeof(payload_size));
    if (mode != 0 || payload_size < 8 || payload_size > size - 16) {
        ESP_LOGE(TAG, "Expected an unencrypted, complete EDL2 model");
        return ESP_ERR_NOT_SUPPORTED;
    }

    // The path constructor initializes ModelContext and module registration;
    // the default constructor in this ESP-DL checkout does not.
    auto model = std::unique_ptr<dl::Model>(new (std::nothrow) dl::Model(
        reinterpret_cast<const char *>(data), fbs::MODEL_LOCATION_IN_FLASH_RODATA, 0));
    if (!model) return ESP_ERR_NO_MEM;
    if (!model->is_built()) {
        ESP_LOGE(TAG, "Model load/build failed; check operators and PSRAM");
        return ESP_FAIL;
    }
    const auto &inputs = model->get_inputs();
    if (inputs.size() != 1 || !inputs.begin()->second ||
        inputs.begin()->second->shape != std::vector<int>({1, height, width, 3}) ||
        (inputs.begin()->second->dtype != dl::DATA_TYPE_INT8 &&
         inputs.begin()->second->dtype != dl::DATA_TYPE_INT16) ||
        inputs.begin()->second->exponent.channel_size() != 1) {
        ESP_LOGE(TAG, "Expected quantized NHWC [1,%d,%d,3] input", height, width);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (model->get_outputs().size() != 6) {
        ESP_LOGE(TAG, "Six-head profile requires exactly box0..2 and score0..2 outputs");
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Both official postprocessors select one integer type for all stages.
    auto output_type = inputs.begin()->second->dtype;
    for (int i = 0; i < 3; ++i) {
        const char *boxes[] = {"box0", "box1", "box2"};
        const char *scores[] = {"score0", "score1", "score2"};
        auto *box = model->get_output(boxes[i]);
        auto *score = model->get_output(scores[i]);
        const int grid_h = height / (8 << i), grid_w = width / (8 << i);
        if (!box || !score || box->shape != std::vector<int>({1, grid_h, grid_w, yolo11_heads ? 64 : 4}) ||
            score->shape != std::vector<int>({1, grid_h, grid_w, static_cast<int>(class_count)}) ||
            box->dtype != output_type || score->dtype != output_type ||
            box->exponent.channel_size() != 1 || score->exponent.channel_size() != 1) {
            ESP_LOGE(TAG, "Incompatible %s output stage %d", yolo11_heads ? "YOLO11" : "ESPDet", i);
            return ESP_ERR_NOT_SUPPORTED;
        }
        ESP_LOGI(TAG, "Stage %d: box_exp=%d score_exp=%d", i, box->get_exponent(), score->get_exponent());
    }
    auto pre = std::unique_ptr<dl::image::ImagePreprocessor>(
        new (std::nothrow) dl::image::ImagePreprocessor(model.get(), {0, 0, 0}, {255, 255, 255}));
    if (!pre) return ESP_ERR_NO_MEM;
    pre->enable_letterbox({114, 114, 114});
    std::unique_ptr<dl::detect::DetectPostprocessor> post;
    if (yolo11_heads) {
        post.reset(new (std::nothrow) dl::detect::yolo11PostProcessor(
            model.get(), pre.get(), score_threshold, nms_iou, 20,
            {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}}));
    } else {
        post.reset(new (std::nothrow) dl::detect::ESPDetPostProcessor(
            model.get(), pre.get(), score_threshold, nms_iou, 20,
            {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}}));
    }
    if (!post) return ESP_ERR_NO_MEM;
    model->minimize();
    s_model = std::move(model);
    s_preprocessor = std::move(pre);
    s_postprocessor = std::move(post);
    s_class_count = class_count;
    ESP_LOGI(TAG, "Ready: ESP-DL %s, RGB565LE -> %dx%d letterbox, classes=%u",
             yolo11_heads ? "YOLO11 six-head" : "ESPDet", width, height,
             static_cast<unsigned>(class_count));
    return ESP_OK;
}

esp_err_t espdl_runner_infer_rgb565(const uint8_t *rgb565, int width, int height,
                                   model_result_t *result, int64_t *inference_us)
{
    if (!rgb565 || !result || !inference_us || width <= 0 || height <= 0) return ESP_ERR_INVALID_ARG;
    if (!s_model || !s_preprocessor || !s_postprocessor) return ESP_ERR_INVALID_STATE;
    *result = {};
    dl::image::img_t img{};
    img.data = const_cast<uint8_t *>(rgb565);
    img.width = width;
    img.height = height;
    img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE;
    s_preprocessor->preprocess(img);
    const int64_t start = esp_timer_get_time();
    s_model->run(); // Single core, same as the current inference task.
    *inference_us = esp_timer_get_time() - start;
    s_postprocessor->clear_result();
    s_postprocessor->postprocess();
    for (const auto &item : s_postprocessor->get_result(width, height)) {
        if (result->count == sizeof(result->items) / sizeof(result->items[0])) break;
        if (item.box.size() < 4 || item.category < 0 ||
            static_cast<size_t>(item.category) >= s_class_count) continue;
        result->items[result->count++] = {
            item.box[0], item.box[1], item.box[2], item.box[3], item.category, item.score};
    }
    return ESP_OK;
}
