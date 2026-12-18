#include "espdl_runner.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include "dl_image_preprocessor.hpp"
#include "dl_model_base.hpp"
#include "esp_log.h"
#include "esp_timer.h"

namespace {
std::unique_ptr<dl::Model> s_model;
std::unique_ptr<dl::image::ImagePreprocessor> s_pre;
dl::TensorBase *s_output;
espdl_classifier_config_t s_config;

float value(size_t i)
{
    if (s_output->dtype == dl::DATA_TYPE_FLOAT) return static_cast<float *>(s_output->data)[i];
    const int raw = s_output->dtype == dl::DATA_TYPE_INT8 ?
        static_cast<int8_t *>(s_output->data)[i] : static_cast<int16_t *>(s_output->data)[i];
    return std::ldexp(static_cast<float>(raw), s_output->get_exponent());
}
}

esp_err_t espdl_classifier_init(const uint8_t *data, size_t size,
                               const espdl_classifier_config_t &config)
{
    if (s_model) return ESP_ERR_INVALID_STATE;
    if (!data || size < 24 || reinterpret_cast<uintptr_t>(data) % 16 ||
        memcmp(data, "EDL2", 4) || config.class_count < 1 || config.class_count > 1024 ||
        config.width < 32 || config.width > 640 || config.height < 32 || config.height > 640)
        return ESP_ERR_INVALID_ARG;
    uint32_t mode, bytes;
    memcpy(&mode, data + 4, 4);
    memcpy(&bytes, data + 8, 4);
    if (mode || bytes < 8 || bytes > size - 16) return ESP_ERR_NOT_SUPPORTED;
    for (size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(config.mean[i]) || !std::isfinite(config.std[i]) || config.std[i] <= 0)
            return ESP_ERR_INVALID_ARG;
    }
    auto model = std::unique_ptr<dl::Model>(new (std::nothrow) dl::Model(
        reinterpret_cast<const char *>(data), fbs::MODEL_LOCATION_IN_FLASH_RODATA, 0));
    if (!model || !model->is_built()) return ESP_FAIL;
    const auto &inputs = model->get_inputs();
    if (inputs.size() != 1 || !inputs.begin()->second || model->get_outputs().size() != 1)
        return ESP_ERR_NOT_SUPPORTED;
    auto *input = inputs.begin()->second;
    auto *output = model->get_outputs().begin()->second;
    if (input->shape != std::vector<int>({1, config.height, config.width, 3}) ||
        (input->dtype != dl::DATA_TYPE_INT8 && input->dtype != dl::DATA_TYPE_INT16) ||
        input->exponent.channel_size() != 1 || !output ||
        (output->shape != std::vector<int>({1, static_cast<int>(config.class_count)}) &&
         output->shape != std::vector<int>({1, 1, 1, static_cast<int>(config.class_count)})) ||
        (output->dtype != dl::DATA_TYPE_INT8 && output->dtype != dl::DATA_TYPE_INT16 &&
         output->dtype != dl::DATA_TYPE_FLOAT) || output->exponent.channel_size() != 1) {
        ESP_LOGE("espdl_classifier", "Expected RGB NHWC image and one [1,C] or [1,1,1,C] output matching labels");
        return ESP_ERR_NOT_SUPPORTED;
    }
    auto pre = std::unique_ptr<dl::image::ImagePreprocessor>(new (std::nothrow)
        dl::image::ImagePreprocessor(model.get(), config.mean, config.std));
    if (!pre) return ESP_ERR_NO_MEM;
    // Mean/std are in pixel units; gesture input is cropped to the detected hand.
    model->minimize();
    s_config = config;
    s_output = output;
    s_model = std::move(model);
    s_pre = std::move(pre);
    ESP_LOGI("espdl_classifier", "Ready: gesture crop classification %dx%d, classes=%u, logits + softmax",
             config.width, config.height, static_cast<unsigned>(config.class_count));
    return ESP_OK;
}

esp_err_t espdl_classifier_infer_crop(const uint8_t *rgb565, int width, int height,
                                     const int crop[4], model_result_t *result,
                                     int64_t *inference_us)
{
    if (!rgb565 || !result || !inference_us || width <= 0 || height <= 0 || width > 65535 || height > 65535)
        return ESP_ERR_INVALID_ARG;
    if (!s_model || !s_pre || !s_output) return ESP_ERR_INVALID_STATE;
    if (!crop || (crop[0] < 0 || crop[1] < 0 || crop[2] >= width || crop[3] >= height ||
                 crop[2] <= crop[0] || crop[3] <= crop[1])) return ESP_ERR_INVALID_ARG;
    *result = {};
    dl::image::img_t img{};
    img.data = const_cast<uint8_t *>(rgb565);
    img.width = width;
    img.height = height;
    img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE;
    s_pre->preprocess(img, std::vector<int>(crop, crop + 4));
    const int64_t start = esp_timer_get_time();
    s_model->run();
    *inference_us = esp_timer_get_time() - start;
    size_t best = 0;
    float maximum = value(0);
    if (!std::isfinite(maximum)) return ESP_FAIL;
    for (size_t i = 1; i < s_config.class_count; ++i) {
        float current = value(i);
        if (!std::isfinite(current)) return ESP_FAIL;
        if (current > maximum) { maximum = current; best = i; }
    }
    double sum = 0;
    for (size_t i = 0; i < s_config.class_count; ++i)
        sum += std::exp(static_cast<double>(value(i) - maximum));
    const float score = static_cast<float>(1.0 / sum);
    result->items[0] = {0, 0, 0, 0, static_cast<int>(best), score};
    result->count = 1;
    return ESP_OK;
}
