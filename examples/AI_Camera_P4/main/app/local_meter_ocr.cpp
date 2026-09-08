#include "local_meter_ocr.h"

#include <cmath>
#include <new>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "board/board_config.h"
#include "app_mode.h"
#include "roi_config.h"
#include "tensorflow/lite/c/common.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

#define LOCAL_OCR_INPUT_WIDTH         48
#define LOCAL_OCR_INPUT_HEIGHT        64
#define LOCAL_OCR_ARENA_SIZE          (512 * 1024)
#define LOCAL_OCR_DIGIT_TRIM_PERCENT  4
#define LOCAL_OCR_CLASS_COUNT         11
#define LOCAL_OCR_NO_TARGET_CLASS     10
#define LOCAL_DIAL_INPUT_SIZE          96
#define LOCAL_DIAL_ARENA_SIZE          (1024 * 1024)

static const char *TAG = "local_meter_ocr";

extern const uint8_t model_start[] asm("_binary_meter_digits_int8_tflite_start");
extern const uint8_t model_end[] asm("_binary_meter_digits_int8_tflite_end");
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
extern const uint8_t dial_model_start[] asm("_binary_meter_dial_int8_tflite_start");
extern const uint8_t dial_model_end[] asm("_binary_meter_dial_int8_tflite_end");
#endif

static const tflite::Model *s_model;
static tflite::MicroInterpreter *s_interpreter;
static uint8_t *s_tensor_arena;
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
static const tflite::Model *s_dial_model;
static tflite::MicroInterpreter *s_dial_interpreter;
static uint8_t *s_dial_tensor_arena;
#endif

static uint8_t gray_pixel(const uint8_t *rgb565_data, int image_width, int x, int y)
{
    const uint8_t *pixel_bytes = rgb565_data + ((y * image_width + x) * 2);
    /* jpeg_codec.c requests BGR element order, which is the driver's
     * small-endian RGB565 byte order. Reassemble before extracting RGB. */
    uint16_t pixel = (uint16_t)pixel_bytes[0] | ((uint16_t)pixel_bytes[1] << 8);
    uint8_t red = (uint8_t)(((pixel >> 11) & 0x1f) * 255 / 31);
    uint8_t green = (uint8_t)(((pixel >> 5) & 0x3f) * 255 / 63);
    uint8_t blue = (uint8_t)((pixel & 0x1f) * 255 / 31);
    return (uint8_t)((77 * red + 150 * green + 29 * blue) >> 8);
}

static uint8_t sample_bilinear(const uint8_t *rgb565_data,
                               int image_width,
                               int left,
                               int top,
                               int width,
                               int height,
                               int output_x,
                               int output_y)
{
    float source_x = ((output_x + 0.5f) * width / LOCAL_OCR_INPUT_WIDTH) - 0.5f;
    float source_y = ((output_y + 0.5f) * height / LOCAL_OCR_INPUT_HEIGHT) - 0.5f;
    int x0 = (int)floorf(source_x);
    int y0 = (int)floorf(source_y);
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    float x_weight = source_x - x0;
    float y_weight = source_y - y0;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= width) x1 = width - 1;
    if (y1 >= height) y1 = height - 1;

    uint8_t top_left = gray_pixel(rgb565_data, image_width, left + x0, top + y0);
    uint8_t top_right = gray_pixel(rgb565_data, image_width, left + x1, top + y0);
    uint8_t bottom_left = gray_pixel(rgb565_data, image_width, left + x0, top + y1);
    uint8_t bottom_right = gray_pixel(rgb565_data, image_width, left + x1, top + y1);
    float top_value = top_left + (top_right - top_left) * x_weight;
    float bottom_value = bottom_left + (bottom_right - bottom_left) * x_weight;
    return (uint8_t)(top_value + (bottom_value - top_value) * y_weight + 0.5f);
}

static uint8_t rgb565_channel(const uint8_t *rgb565_data,
                              int image_width,
                              int x,
                              int y,
                              int channel)
{
    const uint8_t *pixel_bytes = rgb565_data + ((y * image_width + x) * 2);
    uint16_t pixel = (uint16_t)pixel_bytes[0] | ((uint16_t)pixel_bytes[1] << 8);
    if (channel == 0) return (uint8_t)(((pixel >> 11) & 0x1f) * 255 / 31);
    if (channel == 1) return (uint8_t)(((pixel >> 5) & 0x3f) * 255 / 63);
    return (uint8_t)((pixel & 0x1f) * 255 / 31);
}

static uint8_t sample_rgb_bilinear(const uint8_t *rgb565_data,
                                   int image_width,
                                   int left,
                                   int top,
                                   int width,
                                   int height,
                                   int output_x,
                                   int output_y,
                                   int channel)
{
    float source_x = ((output_x + 0.5f) * width / LOCAL_DIAL_INPUT_SIZE) - 0.5f;
    float source_y = ((output_y + 0.5f) * height / LOCAL_DIAL_INPUT_SIZE) - 0.5f;
    int x0 = (int)floorf(source_x);
    int y0 = (int)floorf(source_y);
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    float x_weight = source_x - x0;
    float y_weight = source_y - y0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= width) x1 = width - 1;
    if (y1 >= height) y1 = height - 1;
    float top_left = rgb565_channel(rgb565_data, image_width, left + x0, top + y0, channel);
    float top_right = rgb565_channel(rgb565_data, image_width, left + x1, top + y0, channel);
    float bottom_left = rgb565_channel(rgb565_data, image_width, left + x0, top + y1, channel);
    float bottom_right = rgb565_channel(rgb565_data, image_width, left + x1, top + y1, channel);
    float top_value = top_left + (top_right - top_left) * x_weight;
    float bottom_value = bottom_left + (bottom_right - bottom_left) * x_weight;
    return (uint8_t)(top_value + (bottom_value - top_value) * y_weight + 0.5f);
}

static esp_err_t fill_input(const uint8_t *rgb565_data,
                            int image_width,
                            int image_height,
                            int roi_x,
                            int roi_y,
                            int roi_width,
                            int roi_height,
                            int position,
                            TfLiteTensor *input)
{
    int cell_left = roi_x + (position * roi_width + LOCAL_METER_OCR_DIGIT_COUNT / 2) /
                              LOCAL_METER_OCR_DIGIT_COUNT;
    int cell_right = roi_x + ((position + 1) * roi_width + LOCAL_METER_OCR_DIGIT_COUNT / 2) /
                               LOCAL_METER_OCR_DIGIT_COUNT;
    int trim = (cell_right - cell_left) * LOCAL_OCR_DIGIT_TRIM_PERCENT / 100;
    cell_left += trim;
    cell_right -= trim;
    int cell_width = cell_right - cell_left;

    if (!input || image_width <= 0 || image_height <= 0 ||
        roi_x < 0 || roi_y < 0 || roi_width <= 0 || roi_height <= 0 ||
        roi_x + roi_width > image_width || roi_y + roi_height > image_height ||
        cell_width <= 1 || input->type != kTfLiteInt8) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t minimum = 255;
    uint8_t maximum = 0;
    for (int y = 0; y < roi_height; y++) {
        for (int x = 0; x < cell_width; x++) {
            uint8_t gray = gray_pixel(rgb565_data, image_width, cell_left + x, roi_y + y);
            if (gray < minimum) minimum = gray;
            if (gray > maximum) maximum = gray;
        }
    }

    int range = maximum - minimum;
    const float input_scale = input->params.scale > 0.0f ? input->params.scale : (1.0f / 255.0f);
    const int input_zero_point = input->params.zero_point;
    for (int y = 0; y < LOCAL_OCR_INPUT_HEIGHT; y++) {
        for (int x = 0; x < LOCAL_OCR_INPUT_WIDTH; x++) {
            uint8_t gray = sample_bilinear(rgb565_data,
                                           image_width,
                                           cell_left,
                                           roi_y,
                                           cell_width,
                                           roi_height,
                                           x,
                                           y);
            float normalized = range > 0 ? (float)(gray - minimum) / range : 0.0f;
            int quantized = (int)lroundf(normalized / input_scale) + input_zero_point;
            if (quantized < -128) quantized = -128;
            if (quantized > 127) quantized = 127;
            input->data.int8[y * LOCAL_OCR_INPUT_WIDTH + x] = (int8_t)quantized;
        }
    }

    return ESP_OK;
}

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
static esp_err_t init_dial_model(void)
{
    s_dial_model = tflite::GetModel(dial_model_start);
    if (!s_dial_model || s_dial_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "unsupported dial TFLite model schema");
        return ESP_FAIL;
    }
    /* Keras Flatten keeps a dynamic batch dimension in TFLite. Its graph uses
     * SHAPE, STRIDED_SLICE and PACK before the final RESHAPE. */
    static tflite::MicroMutableOpResolver<8> dial_resolver;
    if (dial_resolver.AddConv2D() != kTfLiteOk ||
        dial_resolver.AddMaxPool2D() != kTfLiteOk ||
        dial_resolver.AddShape() != kTfLiteOk ||
        dial_resolver.AddStridedSlice() != kTfLiteOk ||
        dial_resolver.AddPack() != kTfLiteOk ||
        dial_resolver.AddReshape() != kTfLiteOk ||
        dial_resolver.AddFullyConnected() != kTfLiteOk ||
        dial_resolver.AddSoftmax() != kTfLiteOk) {
        ESP_LOGE(TAG, "failed to register dial TFLite operators");
        return ESP_FAIL;
    }
    s_dial_tensor_arena = (uint8_t *)heap_caps_aligned_alloc(16,
                                                              LOCAL_DIAL_ARENA_SIZE,
                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_dial_tensor_arena) return ESP_ERR_NO_MEM;
    s_dial_interpreter = new tflite::MicroInterpreter(s_dial_model,
                                                       dial_resolver,
                                                       s_dial_tensor_arena,
                                                       LOCAL_DIAL_ARENA_SIZE);
    if (!s_dial_interpreter || s_dial_interpreter->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "dial TFLite tensor allocation failed");
        return ESP_FAIL;
    }
    TfLiteTensor *input = s_dial_interpreter->input(0);
    TfLiteTensor *output = s_dial_interpreter->output(0);
    if (!input || !output || input->type != kTfLiteInt8 || output->type != kTfLiteInt8 ||
        input->dims->size != 4 || input->dims->data[1] != LOCAL_DIAL_INPUT_SIZE ||
        input->dims->data[2] != LOCAL_DIAL_INPUT_SIZE || input->dims->data[3] != 3 ||
        output->dims->data[output->dims->size - 1] != LOCAL_OCR_CLASS_COUNT) {
        ESP_LOGE(TAG, "unexpected dial TFLite tensor shape or type");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "dial model ready bytes=%u arena=%u input_scale=%.7f input_zero=%d",
             (unsigned)(dial_model_end - dial_model_start), LOCAL_DIAL_ARENA_SIZE,
             input->params.scale, input->params.zero_point);
    return ESP_OK;
}

static esp_err_t recognize_dial(const uint8_t *rgb565_data,
                                int image_width,
                                int image_height,
                                int roi_x,
                                int roi_y,
                                int roi_width,
                                int roi_height,
                                int *dial,
                                float *confidence)
{
    if (!s_dial_interpreter || !dial || !confidence || roi_x < 0 || roi_y < 0 ||
        roi_width <= 1 || roi_height <= 1 || roi_x + roi_width > image_width ||
        roi_y + roi_height > image_height) return ESP_ERR_INVALID_SIZE;
    TfLiteTensor *input = s_dial_interpreter->input(0);
    TfLiteTensor *output = s_dial_interpreter->output(0);
    const float scale = input->params.scale > 0.0f ? input->params.scale : (1.0f / 255.0f);
    const int zero_point = input->params.zero_point;
    for (int y = 0; y < LOCAL_DIAL_INPUT_SIZE; y++) {
        for (int x = 0; x < LOCAL_DIAL_INPUT_SIZE; x++) {
            for (int channel = 0; channel < 3; channel++) {
                uint8_t value = sample_rgb_bilinear(rgb565_data, image_width, roi_x, roi_y,
                                                    roi_width, roi_height, x, y, channel);
                int quantized = (int)lroundf((value / 255.0f) / scale) + zero_point;
                if (quantized < -128) quantized = -128;
                if (quantized > 127) quantized = 127;
                input->data.int8[(y * LOCAL_DIAL_INPUT_SIZE + x) * 3 + channel] = (int8_t)quantized;
            }
        }
    }
    if (s_dial_interpreter->Invoke() != kTfLiteOk) return ESP_FAIL;
    int best_class = 0;
    int8_t best_value = output->data.int8[0];
    for (int class_id = 1; class_id < LOCAL_OCR_CLASS_COUNT; class_id++) {
        if (output->data.int8[class_id] > best_value) {
            best_value = output->data.int8[class_id];
            best_class = class_id;
        }
    }
    *dial = best_class;
    *confidence = (best_value - output->params.zero_point) * output->params.scale;
    if (*confidence < 0.0f) *confidence = 0.0f;
    return ESP_OK;
}
#endif

esp_err_t local_meter_ocr_init(void)
{
    s_model = tflite::GetModel(model_start);
    if (!s_model || s_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "unsupported TFLite model schema");
        return ESP_FAIL;
    }

    static tflite::MicroMutableOpResolver<5> resolver;
    if (resolver.AddConv2D() != kTfLiteOk ||
        resolver.AddMaxPool2D() != kTfLiteOk ||
        resolver.AddMean() != kTfLiteOk ||
        resolver.AddFullyConnected() != kTfLiteOk ||
        resolver.AddSoftmax() != kTfLiteOk) {
        ESP_LOGE(TAG, "failed to register TFLite operators");
        return ESP_FAIL;
    }

    s_tensor_arena = (uint8_t *)heap_caps_aligned_alloc(16,
                                                         LOCAL_OCR_ARENA_SIZE,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tensor_arena) {
        return ESP_ERR_NO_MEM;
    }

    s_interpreter = new tflite::MicroInterpreter(s_model,
                                                  resolver,
                                                  s_tensor_arena,
                                                  LOCAL_OCR_ARENA_SIZE);
    if (!s_interpreter || s_interpreter->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "TFLite tensor allocation failed");
        return ESP_FAIL;
    }

    TfLiteTensor *input = s_interpreter->input(0);
    TfLiteTensor *output = s_interpreter->output(0);
    if (!input || !output || input->type != kTfLiteInt8 || output->type != kTfLiteInt8 ||
        input->dims->size != 4 || input->dims->data[1] != LOCAL_OCR_INPUT_HEIGHT ||
        input->dims->data[2] != LOCAL_OCR_INPUT_WIDTH ||
        output->dims->data[output->dims->size - 1] != LOCAL_OCR_CLASS_COUNT) {
        ESP_LOGE(TAG, "unexpected TFLite tensor shape or type");
        return ESP_FAIL;
    }

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    ESP_RETURN_ON_ERROR(init_dial_model(), TAG, "dial model init failed");
#endif

    ESP_LOGI(TAG,
             "model ready bytes=%u arena=%u input_scale=%.7f input_zero=%d output_scale=%.7f output_zero=%d",
             (unsigned)(model_end - model_start),
             LOCAL_OCR_ARENA_SIZE,
             input->params.scale,
             input->params.zero_point,
             output->params.scale,
             output->params.zero_point);
    return ESP_OK;
}

static esp_err_t recognize_integer_region(const uint8_t *rgb565_data,
                                          int image_width,
                                          int image_height,
                                          int roi_x,
                                          int roi_y,
                                          int roi_width,
                                          int roi_height,
                                          local_meter_ocr_result_t *result)
{
    if (!s_interpreter || !rgb565_data || !result || image_width <= 0 || image_height <= 0 ||
        roi_x < 0 || roi_y < 0 || roi_width <= 1 || roi_height <= 1 ||
        roi_x + roi_width > image_width || roi_y + roi_height > image_height) {
        return ESP_ERR_INVALID_ARG;
    }

    result->reading[0] = '\0';
    result->average_confidence = 0.0f;
    result->no_target = false;
    TfLiteTensor *input = s_interpreter->input(0);
    TfLiteTensor *output = s_interpreter->output(0);
    const float output_scale = output->params.scale > 0.0f ? output->params.scale : (1.0f / 256.0f);
    const int output_zero_point = output->params.zero_point;

    for (int position = 0; position < LOCAL_METER_OCR_DIGIT_COUNT; position++) {
        esp_err_t ret = fill_input(rgb565_data,
                                   image_width,
                                   image_height,
                                   roi_x,
                                   roi_y,
                                   roi_width,
                                   roi_height,
                                   position,
                                   input);
        if (ret != ESP_OK) {
            return ret;
        }

        if (s_interpreter->Invoke() != kTfLiteOk) {
            return ESP_FAIL;
        }

        int best_class = 0;
        int8_t best_value = output->data.int8[0];
        for (int class_id = 1; class_id < LOCAL_OCR_CLASS_COUNT; class_id++) {
            if (output->data.int8[class_id] > best_value) {
                best_value = output->data.int8[class_id];
                best_class = class_id;
            }
        }

        float confidence = (best_value - output_zero_point) * output_scale;
        if (confidence < 0.0f) confidence = 0.0f;
        result->digits[position] = best_class;
        result->digit_confidence[position] = confidence;
        result->average_confidence += confidence;
        ESP_LOGI(TAG, "position=%d class=%d confidence=%.3f", position, best_class, confidence);

        if (best_class == LOCAL_OCR_NO_TARGET_CLASS) {
            result->no_target = true;
        } else if (!result->no_target) {
            result->reading[position] = (char)('0' + best_class);
        }
    }

    result->average_confidence /= LOCAL_METER_OCR_DIGIT_COUNT;
    result->reading[LOCAL_METER_OCR_DIGIT_COUNT] = '\0';
    return ESP_OK;
}

esp_err_t local_meter_ocr_recognize_roi_rgb565(const uint8_t *roi_rgb565_data,
                                                int roi_width,
                                                int roi_height,
                                                local_meter_ocr_result_t *result)
{
    return recognize_integer_region(roi_rgb565_data, roi_width, roi_height,
                                    0, 0, roi_width, roi_height, result);
}

esp_err_t local_meter_ocr_recognize_water_rgb565(const uint8_t *rgb565_data,
                                                  int image_width,
                                                  int image_height,
                                                  local_water_meter_result_t *result)
{
#if DIGIT_APP_MODE != DIGIT_APP_MODE_WATER_OCR
    (void)rgb565_data;
    (void)image_width;
    (void)image_height;
    (void)result;
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!result) return ESP_ERR_INVALID_ARG;
    water_roi_config_t config;
    ESP_RETURN_ON_ERROR(roi_config_get(&config), TAG, "ROI config unavailable");
    const roi_rect_t *dial_rois[LOCAL_METER_DIAL_COUNT] = {
        &config.dial_01, &config.dial_001, &config.dial_0001, &config.dial_00001,
    };
    memset(result, 0, sizeof(*result));
    ESP_RETURN_ON_ERROR(recognize_integer_region(rgb565_data, image_width, image_height,
                                                  config.integer.x, config.integer.y,
                                                  config.integer.width, config.integer.height,
                                                  &result->integer),
                        TAG, "integer recognition failed");
    result->unreadable = result->integer.no_target;
    result->average_confidence = result->integer.average_confidence * LOCAL_METER_OCR_DIGIT_COUNT;
    for (int index = 0; index < LOCAL_METER_DIAL_COUNT; index++) {
        const roi_rect_t *roi = dial_rois[index];
        ESP_RETURN_ON_ERROR(recognize_dial(rgb565_data, image_width, image_height,
                                           roi->x, roi->y, roi->width, roi->height,
                                           &result->dials[index],
                                           &result->dial_confidence[index]),
                            TAG, "dial recognition failed");
        result->average_confidence += result->dial_confidence[index];
        if (result->dials[index] == LOCAL_OCR_NO_TARGET_CLASS) result->unreadable = true;
    }
    result->average_confidence /= LOCAL_METER_OCR_DIGIT_COUNT + LOCAL_METER_DIAL_COUNT;
    if (!result->unreadable) {
        memcpy(result->reading, result->integer.reading, LOCAL_METER_OCR_DIGIT_COUNT);
        result->reading[LOCAL_METER_OCR_DIGIT_COUNT] = '.';
        for (int index = 0; index < LOCAL_METER_DIAL_COUNT; index++) {
            result->reading[LOCAL_METER_OCR_DIGIT_COUNT + 1 + index] =
                (char)('0' + result->dials[index]);
        }
        result->reading[LOCAL_METER_READING_LENGTH] = '\0';
    }
    return ESP_OK;
#endif
}
