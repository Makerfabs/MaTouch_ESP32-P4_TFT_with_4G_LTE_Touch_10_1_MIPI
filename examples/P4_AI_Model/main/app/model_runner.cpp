#include "model_runner.h"
#include "espdl_runner.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

namespace {

constexpr char TAG[] = "model_runner";
constexpr size_t kHeaderSize = 64;
constexpr size_t kMaxLabels = 1024;
constexpr size_t kArenaBytes = 10 * 1024 * 1024;
constexpr size_t kMaxCandidates = 1024;
constexpr char kMagic[8] = {'P', '4', 'M', 'O', 'D', '0', '1', '\0'};

struct PackageHeader {
    char magic[8];
    uint32_t version;
    uint32_t manifest_size;
    uint32_t labels_size;
    uint32_t model_size;
    uint8_t sha256[32];
    uint8_t reserved[8];
};
static_assert(sizeof(PackageHeader) == kHeaderSize, "Model package header must be 64 bytes");

struct Candidate {
    float x1;
    float y1;
    float x2;
    float y2;
    float score;
    int label;
};

const esp_partition_t *s_partition;
esp_partition_mmap_handle_t s_mmap_handle;
const uint8_t *s_mapped_partition;
const tflite::Model *s_model;
tflite::MicroInterpreter *s_interpreter;
uint8_t *s_tensor_arena;
TfLiteTensor *s_input;
TfLiteTensor *s_output;
char *s_labels[kMaxLabels];
char s_model_name[96] = "model";
size_t s_label_count;
int s_input_width;
int s_input_height;
bool s_classifier;
bool s_espdl;
bool s_hand_gesture;
bool s_yolo11_heads;
bool s_letterbox;
float s_score_threshold = 0.25f;
float s_nms_iou = 0.65f;
int s_pad_value = 114;
int s_max_detections = 20;

float json_number(const cJSON *object, const char *key, float fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsNumber(item) ? (float)item->valuedouble : fallback;
}

const char *json_string(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

bool parse_labels(const uint8_t *data, size_t size)
{
    if (memchr(data, '\0', size)) return false;
    char *text = static_cast<char *>(malloc(size + 1));
    if (!text) return false;
    memcpy(text, data, size);
    text[size] = '\0';
    char *cursor = text;
    while (*cursor && s_label_count < kMaxLabels) {
        char *line = cursor;
        char *end = strchr(cursor, '\n');
        if (end) {
            *end = '\0';
            cursor = end + 1;
        } else {
            cursor += strlen(cursor);
        }
        size_t length = strlen(line);
        if (length && line[length - 1] == '\r') line[--length] = '\0';
        if (length) {
            s_labels[s_label_count] = strdup(line);
            if (!s_labels[s_label_count]) {
                free(text);
                return false;
            }
            s_label_count++;
        }
    }
    const bool complete = !*cursor;
    free(text);
    return s_label_count > 0 && complete;
}

bool add_model_operators(tflite::MicroMutableOpResolver<15> &resolver)
{
    // Actual FlatBuffer inventory: model/gesture_operator_inventory.json.
    // The calibration report lists SLICE, but the exported model uses SPLIT_V.
    // Keep SLICE registered for compatible exports too.
    return resolver.AddAdd() == kTfLiteOk &&
           resolver.AddConcatenation() == kTfLiteOk &&
           resolver.AddConv2D() == kTfLiteOk &&
           resolver.AddLogistic() == kTfLiteOk &&
           resolver.AddMaxPool2D() == kTfLiteOk &&
           resolver.AddMul() == kTfLiteOk &&
           resolver.AddPad() == kTfLiteOk &&
           resolver.AddPadV2() == kTfLiteOk &&
           resolver.AddQuantize() == kTfLiteOk &&
           resolver.AddReshape() == kTfLiteOk &&
           resolver.AddResizeNearestNeighbor() == kTfLiteOk &&
           resolver.AddSlice() == kTfLiteOk &&
           resolver.AddSplitV() == kTfLiteOk &&
           resolver.AddSub() == kTfLiteOk &&
           resolver.AddTranspose() == kTfLiteOk;
}

uint8_t channel(const uint8_t *data, int width, int x, int y, int channel_index)
{
    const uint8_t *p = data + (static_cast<size_t>(y) * width + x) * 2;
    uint16_t pixel = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    if (channel_index == 0) return static_cast<uint8_t>(((pixel >> 11) & 31) * 255 / 31);
    if (channel_index == 1) return static_cast<uint8_t>(((pixel >> 5) & 63) * 255 / 63);
    return static_cast<uint8_t>((pixel & 31) * 255 / 31);
}

uint8_t sample_channel(const uint8_t *data, int width, int height, int dst_x, int dst_y,
                       int resized_width, int resized_height, int left, int top, int c)
{
    float sx = ((dst_x - left + 0.5f) * width / resized_width) - 0.5f;
    float sy = ((dst_y - top + 0.5f) * height / resized_height) - 0.5f;
    sx = fmaxf(0.0f, fminf(sx, width - 1.0f));
    sy = fmaxf(0.0f, fminf(sy, height - 1.0f));
    int x0 = static_cast<int>(sx), y0 = static_cast<int>(sy);
    int x1 = std::min(x0 + 1, width - 1), y1 = std::min(y0 + 1, height - 1);
    float fx = sx - x0, fy = sy - y0;
    float a = channel(data, width, x0, y0, c) * (1 - fx) + channel(data, width, x1, y0, c) * fx;
    float b = channel(data, width, x0, y1, c) * (1 - fx) + channel(data, width, x1, y1, c) * fx;
    return static_cast<uint8_t>(a * (1 - fy) + b * fy + 0.5f);
}

esp_err_t fill_input(const uint8_t *rgb565, int width, int height)
{
    if (!rgb565 || !s_input || width <= 0 || height <= 0 || s_input->type != kTfLiteInt8 ||
        s_input->dims->size != 4 || s_input->dims->data[0] != 1 ||
        s_input->dims->data[1] != s_input_height || s_input->dims->data[2] != s_input_width ||
        s_input->dims->data[3] != 3 || s_input->params.scale <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int resized_width = s_input_width;
    int resized_height = s_input_height;
    int left = 0, top = 0;
    if (s_letterbox) {
        float scale = fminf(static_cast<float>(s_input_width) / width,
                            static_cast<float>(s_input_height) / height);
        // Match the training pipeline's allow_scale_up=False behavior.
        scale = fminf(scale, 1.0f);
        resized_width = std::max(1, static_cast<int>(width * scale + 0.5f));
        resized_height = std::max(1, static_cast<int>(height * scale + 0.5f));
        left = (s_input_width - resized_width) / 2;
        top = (s_input_height - resized_height) / 2;
    }

    const float inv_scale = 1.0f / s_input->params.scale;
    const int zero_point = s_input->params.zero_point;
    for (int y = 0; y < s_input_height; ++y) {
        for (int x = 0; x < s_input_width; ++x) {
            bool inside = x >= left && x < left + resized_width && y >= top && y < top + resized_height;
            for (int c = 0; c < 3; ++c) {
                uint8_t pixel = inside ? sample_channel(rgb565, width, height, x, y,
                                                        resized_width, resized_height, left, top, c)
                                       : static_cast<uint8_t>(s_pad_value);
                // ModelAssistant calibrates this graph with RGB pixels in [0,1].
                float real_value = pixel / 255.0f;
                int32_t quantized = static_cast<int32_t>(lrintf(real_value * inv_scale)) + zero_point;
                quantized = std::max(-128, std::min(127, static_cast<int>(quantized)));
                s_input->data.int8[(static_cast<size_t>(y) * s_input_width + x) * 3 + c] =
                    static_cast<int8_t>(quantized);
            }
        }
    }
    return ESP_OK;
}

float dequantize_output(int index)
{
    if (s_output->type == kTfLiteInt8) {
        return (static_cast<int32_t>(s_output->data.int8[index]) - s_output->params.zero_point) *
               s_output->params.scale;
    }
    if (s_output->type == kTfLiteUInt8) {
        return (static_cast<int32_t>(s_output->data.uint8[index]) - s_output->params.zero_point) *
               s_output->params.scale;
    }
    if (s_output->type == kTfLiteFloat32) return s_output->data.f[index];
    return 0.0f;
}

float intersection_over_union(const Candidate &a, const Candidate &b)
{
    float iw = fmaxf(0, fminf(a.x2, b.x2) - fmaxf(a.x1, b.x1));
    float ih = fmaxf(0, fminf(a.y2, b.y2) - fmaxf(a.y1, b.y1));
    float intersection = iw * ih;
    float area_a = fmaxf(0, a.x2 - a.x1) * fmaxf(0, a.y2 - a.y1);
    float area_b = fmaxf(0, b.x2 - b.x1) * fmaxf(0, b.y2 - b.y1);
    float denom = area_a + area_b - intersection;
    return denom > 0 ? intersection / denom : 0;
}

int compare_candidates(const void *lhs, const void *rhs)
{
    const Candidate *a = static_cast<const Candidate *>(lhs);
    const Candidate *b = static_cast<const Candidate *>(rhs);
    return a->score < b->score ? 1 : a->score > b->score ? -1 : 0;
}

esp_err_t decode_classification(model_result_t *result)
{
    if (s_output->dims->size < 2 || s_output->dims->data[0] != 1) return ESP_ERR_INVALID_SIZE;
    int classes = s_output->dims->data[s_output->dims->size - 1];
    if (classes != static_cast<int>(s_label_count) || classes <= 0) return ESP_ERR_INVALID_SIZE;
    int best = 0;
    float best_score = dequantize_output(0);
    for (int i = 1; i < classes; ++i) {
        float score = dequantize_output(i);
        if (score > best_score) { best_score = score; best = i; }
    }
    result->items[0] = {0, 0, 0, 0, best, best_score};
    result->count = 1;
    return ESP_OK;
}

esp_err_t decode_detection(int image_width, int image_height, model_result_t *result)
{
    if (s_output->type != kTfLiteInt8 || s_output->dims->size != 3 ||
        s_output->dims->data[0] != 1 || s_output->dims->data[2] != static_cast<int>(s_label_count) + 5 ||
        s_output->params.scale <= 0) return ESP_ERR_INVALID_SIZE;

    int records = s_output->dims->data[1];
    Candidate *candidates = static_cast<Candidate *>(calloc(std::min(records, static_cast<int>(kMaxCandidates)), sizeof(Candidate)));
    if (!candidates) return ESP_ERR_NO_MEM;
    int count = 0;

    float scale = fminf(static_cast<float>(s_input_width) / image_width,
                        static_cast<float>(s_input_height) / image_height);
    scale = fminf(scale, 1.0f);
    int resized_width = std::max(1, static_cast<int>(image_width * scale + 0.5f));
    int resized_height = std::max(1, static_cast<int>(image_height * scale + 0.5f));
    int left = (s_input_width - resized_width) / 2;
    int top = (s_input_height - resized_height) / 2;
    float actual_scale_x = static_cast<float>(resized_width) / image_width;
    float actual_scale_y = static_cast<float>(resized_height) / image_height;

    for (int i = 0; i < records && count < static_cast<int>(kMaxCandidates); ++i) {
        int base = i * s_output->dims->data[2];
        float objectness = dequantize_output(base + 4) / 100.0f;
        if (objectness < 0.001f) continue;
        int best_label = 0;
        float class_score = dequantize_output(base + 5) / 100.0f;
        for (int c = 1; c < static_cast<int>(s_label_count); ++c) {
            float score = dequantize_output(base + 5 + c) / 100.0f;
            if (score > class_score) { class_score = score; best_label = c; }
        }
        float confidence = objectness * class_score;
        if (confidence < s_score_threshold) continue;

        float cx = dequantize_output(base) - left;
        float cy = dequantize_output(base + 1) - top;
        float bw = dequantize_output(base + 2);
        float bh = dequantize_output(base + 3);
        Candidate &candidate = candidates[count++];
        candidate.x1 = fmaxf(0, (cx - bw * 0.5f) / actual_scale_x);
        candidate.y1 = fmaxf(0, (cy - bh * 0.5f) / actual_scale_y);
        candidate.x2 = fminf(image_width, (cx + bw * 0.5f) / actual_scale_x);
        candidate.y2 = fminf(image_height, (cy + bh * 0.5f) / actual_scale_y);
        candidate.score = confidence;
        candidate.label = best_label;
    }

    qsort(candidates, count, sizeof(Candidate), compare_candidates);
    bool *suppressed = static_cast<bool *>(calloc(count ? count : 1, sizeof(bool)));
    if (!suppressed) { free(candidates); return ESP_ERR_NO_MEM; }
    for (int i = 0; i < count && result->count < static_cast<size_t>(s_max_detections); ++i) {
        if (suppressed[i]) continue;
        const Candidate &a = candidates[i];
        result->items[result->count++] = {static_cast<int>(a.x1), static_cast<int>(a.y1),
                                          static_cast<int>(a.x2), static_cast<int>(a.y2),
                                          a.label, a.score};
        for (int j = i + 1; j < count; ++j) {
            if (!suppressed[j] && candidates[j].label == a.label &&
                intersection_over_union(a, candidates[j]) > s_nms_iou) suppressed[j] = true;
        }
    }
    free(suppressed);
    free(candidates);
    return ESP_OK;
}

}  // namespace

esp_err_t model_runner_init(void)
{
    ESP_LOGI(TAG, "Model loader: yolo11-six-head-v1 (TFLite + ESP-DL)");
    s_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                           static_cast<esp_partition_subtype_t>(0x40), "model");
    if (!s_partition || s_partition->size < kHeaderSize) {
        ESP_LOGE(TAG, "Model partition was not found; check partitions.csv and flash the model image at 0xA10000");
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t ret = esp_partition_mmap(s_partition, 0, s_partition->size,
                                       ESP_PARTITION_MMAP_DATA, (const void **)&s_mapped_partition,
                                       &s_mmap_handle);
    if (ret != ESP_OK) return ret;

    PackageHeader header{};
    memcpy(&header, s_mapped_partition, sizeof(header));
    uint64_t payload_size = static_cast<uint64_t>(header.manifest_size) + header.labels_size + header.model_size;
    if (memcmp(header.magic, kMagic, sizeof(kMagic)) != 0 || header.version != 1 ||
        header.manifest_size == 0 || header.manifest_size > 4096 || header.labels_size == 0 ||
        header.labels_size > 65536 || header.model_size == 0 || payload_size > s_partition->size - kHeaderSize) {
        ESP_LOGE(TAG, "Invalid model package header or package does not fit partition");
        return ESP_ERR_INVALID_SIZE;
    }

    const uint8_t *manifest_data = s_mapped_partition + kHeaderSize;
    const uint8_t *labels_data = manifest_data + header.manifest_size;
    const uint8_t *model_data = labels_data + header.labels_size;
    uint8_t digest[32];
    if (mbedtls_sha256(model_data, header.model_size, digest, 0) != 0 ||
        memcmp(digest, header.sha256, sizeof(digest)) != 0) {
        ESP_LOGE(TAG, "Model SHA-256 verification failed");
        return ESP_ERR_INVALID_CRC;
    }

    char *manifest_text = static_cast<char *>(malloc(header.manifest_size + 1));
    if (!manifest_text) return ESP_ERR_NO_MEM;
    memcpy(manifest_text, manifest_data, header.manifest_size);
    manifest_text[header.manifest_size] = '\0';
    cJSON *manifest = cJSON_Parse(manifest_text);
    free(manifest_text);
    if (!manifest) return ESP_ERR_INVALID_ARG;

    const char *task = json_string(manifest, "task");
    const char *algorithm = json_string(manifest, "algorithm");
    const char *backend = json_string(manifest, "backend");
    const char *target = json_string(manifest, "target");
    const char *profile = json_string(manifest, "profile");
    const bool is_tflite = header.model_size >= 8 && memcmp(model_data + 4, "TFL3", 4) == 0;
    const bool is_espdl = header.model_size >= 16 && memcmp(model_data, "EDL2", 4) == 0;
    const bool legacy = !cJSON_GetObjectItemCaseSensitive(manifest, "backend");
    if ((target && strcmp(target, "esp32p4") != 0) ||
        (!legacy && (!target || !backend || !profile)) ||
        (legacy && !is_tflite)) {
        cJSON_Delete(manifest);
        ESP_LOGE(TAG, "Invalid backend/target/profile or unsupported legacy model payload");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (backend && strcmp(backend, "espdl") == 0) {
        const bool hand_gesture = profile && strcmp(profile, "espdl_hand_gesture_v1") == 0;
        const bool yolo11_heads = profile && strcmp(profile, "espdl_yolo11_heads_v1") == 0;
        if (hand_gesture) {
            espdl_classifier_config_t config{};
            config.width = static_cast<int>(json_number(manifest, "input_width", 0));
            config.height = static_cast<int>(json_number(manifest, "input_height", 0));
            const char *layout = json_string(manifest, "input_layout");
            const char *color = json_string(manifest, "input_color");
            const char *resize = json_string(manifest, "resize");
            const char *normalization = json_string(manifest, "input_normalization");
            const char *output = json_string(manifest, "output_kind");
            const auto *mean = cJSON_GetObjectItemCaseSensitive(manifest, "input_mean");
            const auto *stddev = cJSON_GetObjectItemCaseSensitive(manifest, "input_std");
            const char *channel_order = json_string(manifest, "input_channel_order");
            const auto *channel_order_item = cJSON_GetObjectItemCaseSensitive(manifest, "input_channel_order");
            bool valid = is_espdl && task && strcmp(task, "classification") == 0 &&
                layout && strcmp(layout, "NHWC") == 0 && color && strcmp(color, "RGB") == 0 &&
                resize && strcmp(resize, "stretch") == 0 && normalization &&
                strcmp(normalization, "mean_std") == 0 && output &&
                strcmp(output, "logits") == 0 &&
                cJSON_IsArray(mean) && cJSON_GetArraySize(mean) == 3 &&
                cJSON_IsArray(stddev) && cJSON_GetArraySize(stddev) == 3 &&
                (!channel_order_item || (channel_order &&
                 strcmp(channel_order, "RGB") == 0));
            for (int i = 0; valid && i < 3; ++i) {
                const auto *m = cJSON_GetArrayItem(mean, i);
                const auto *s = cJSON_GetArrayItem(stddev, i);
                valid = cJSON_IsNumber(m) && cJSON_IsNumber(s) &&
                    std::isfinite(m->valuedouble) && m->valuedouble >= 0 && m->valuedouble <= 255 &&
                    std::isfinite(s->valuedouble) && s->valuedouble > 0;
                if (valid) { config.mean[i] = m->valuedouble; config.std[i] = s->valuedouble; }
            }
            if (!valid || !parse_labels(labels_data, header.labels_size)) {
                ESP_LOGE(TAG, "Invalid classification metadata: require RGB/stretch, mean/std, output_kind and labels");
                cJSON_Delete(manifest);
                return ESP_ERR_NOT_SUPPORTED;
            }
            config.class_count = s_label_count;
            uint32_t classifier_size = header.model_size;
            uint32_t detector_offset = 0;
            uint32_t detector_size = 0;
            const auto *cls_size_item = cJSON_GetObjectItemCaseSensitive(manifest, "classifier_model_size");
            const auto *det_offset_item = cJSON_GetObjectItemCaseSensitive(manifest, "hand_detector_offset");
            const auto *det_size_item = cJSON_GetObjectItemCaseSensitive(manifest, "hand_detector_size");
            auto valid_size = [](const cJSON *item) {
                return cJSON_IsNumber(item) && std::isfinite(item->valuedouble) &&
                    item->valuedouble >= 24 && item->valuedouble <= UINT32_MAX &&
                    std::floor(item->valuedouble) == item->valuedouble;
            };
            if (valid_size(cls_size_item) && valid_size(det_offset_item) && valid_size(det_size_item)) {
                classifier_size = static_cast<uint32_t>(cls_size_item->valuedouble);
                detector_offset = static_cast<uint32_t>(det_offset_item->valuedouble);
                detector_size = static_cast<uint32_t>(det_size_item->valuedouble);
            }
            {
                constexpr const char *gesture_labels[] = {
                    "one", "two", "three", "four", "five", "like", "ok", "no_gesture", "call", "dislike", "no_hand"};
                for (size_t i = 0; valid && i < 11; ++i)
                    valid = i < s_label_count && strcmp(s_labels[i], gesture_labels[i]) == 0;
                valid = valid && s_label_count == 11 && strcmp(s_labels[10], "no_hand") == 0 &&
                    config.width == 128 && config.height == 128 &&
                    classifier_size >= 24 && classifier_size <= header.model_size &&
                    detector_offset >= classifier_size && (detector_offset % 16) == 0 && detector_size >= 24 &&
                    detector_offset <= header.model_size && detector_size <= header.model_size - detector_offset &&
                    memcmp(model_data + detector_offset, "EDL2", 4) == 0;
                if (!valid) {
                    ESP_LOGE(TAG, "Hand gesture profile requires bundled detector, RGB 128x128 classifier, and 11 ordered labels");
                    cJSON_Delete(manifest);
                    return ESP_ERR_NOT_SUPPORTED;
                }
            }
            ESP_LOGI(TAG, "Auto backend=espdl task=classification profile=%s classes=%u", profile,
                     static_cast<unsigned>(s_label_count));
            cJSON_Delete(manifest);
            esp_err_t cls_ret = espdl_runner_init(model_data + detector_offset, detector_size, 1, 0.25f, 0.5f);
            if (cls_ret == ESP_OK) cls_ret = espdl_classifier_init(model_data, classifier_size, config);
            if (cls_ret == ESP_OK) {
                s_espdl = true;
                s_classifier = true;
                s_hand_gesture = true;
                ESP_LOGI(TAG, "Hand gesture pipeline ready: ESPDet crop -> RGB classifier");
            }
            return cls_ret;
        }
        const float threshold = json_number(manifest, "score_threshold", 0.25f);
        const float nms = json_number(manifest, "nms_iou", 0.5f);
        const int width = static_cast<int>(json_number(manifest, "input_width", 0));
        const int height = static_cast<int>(json_number(manifest, "input_height", 0));
        const char *layout = json_string(manifest, "input_layout");
        const char *color = json_string(manifest, "input_color");
        const char *normalization = json_string(manifest, "input_normalization");
        const char *resize = json_string(manifest, "resize");
        ESP_LOGI(TAG, "Package backend=espdl profile=%s task=%s payload=%.4s score=%.3f nms=%.3f",
                 profile ? profile : "(missing)", task ? task : "(missing)",
                 reinterpret_cast<const char *>(model_data), threshold, nms);
        const char *reason = nullptr;
        if (!is_espdl) reason = "payload must be an EDL2 model";
        else if (!profile || (strcmp(profile, "espdl_espdet_224_v1") != 0 &&
                              strcmp(profile, "espdl_espdet_v1") != 0 && !yolo11_heads))
            reason = "unsupported ESP-DL detection profile";
        else if (!task || strcmp(task, "detection") != 0) reason = "task must be detection";
        else if (!(threshold > 0 && threshold < 1 && nms > 0 && nms < 1))
            reason = "score_threshold and nms_iou must be strictly between 0 and 1";
        else if (!parse_labels(labels_data, header.labels_size) || s_label_count >= 64)
            reason = "invalid detection labels; expected 1..63 non-empty labels";
        else if ((!layout || strcmp(layout, "NHWC") != 0 || !color ||
                 strcmp(color, "RGB") != 0 || !normalization || strcmp(normalization, "divide_255") != 0 ||
                 !resize || strcmp(resize, "letterbox") != 0 || width < 32 || width > 640 ||
                 height < 32 || height > 640 || width % 32 || height % 32 ||
                 json_number(manifest, "pad_value", -1) != 114))
            reason = "Detection requires RGB NHWC, divide_255, letterbox114 and dimensions divisible by 32";
        else if (strcmp(profile, "espdl_espdet_224_v1") == 0 && (width != 224 || height != 224))
            reason = "Legacy ESPDet224 profile requires 224x224 input";
        if (reason) {
            ESP_LOGE(TAG, "ESP-DL package rejected: %s", reason);
            cJSON_Delete(manifest);
            return ESP_ERR_NOT_SUPPORTED;
        }
        ESP_LOGI(TAG, "Auto backend=espdl profile=%s classes=%u", profile, static_cast<unsigned>(s_label_count));
        cJSON_Delete(manifest);
        esp_err_t dl_ret = espdl_runner_init(model_data, header.model_size, s_label_count, threshold, nms,
                              yolo11_heads, width, height);
        if (dl_ret == ESP_OK) { s_espdl = true; s_classifier = false; s_yolo11_heads = yolo11_heads; }
        return dl_ret;
    }
    if (!is_tflite || (!legacy && strcmp(backend, "tflite") != 0) ||
        (!legacy && (!algorithm || strcmp(profile, algorithm) != 0))) {
        cJSON_Delete(manifest);
        ESP_LOGE(TAG, "Unknown backend or TFLite payload/profile mismatch");
        return ESP_ERR_NOT_SUPPORTED;
    }
    ESP_LOGI(TAG, "Auto backend=tflite%s", legacy ? " (legacy v1 package)" : "");
    const char *model_name = json_string(manifest, "model_name");
    const char *layout = json_string(manifest, "input_layout");
    const char *color = json_string(manifest, "input_color");
    if (model_name) snprintf(s_model_name, sizeof(s_model_name), "%s", model_name);
    const char *normalization = json_string(manifest, "input_normalization");
    const char *resize = json_string(manifest, "resize");
    s_classifier = task && strcmp(task, "classification") == 0;
    bool supported_algorithm = s_classifier ? (algorithm && strcmp(algorithm, "classifier_v1") == 0)
                                            : (task && strcmp(task, "detection") == 0 && algorithm &&
                                               strcmp(algorithm, "swift_yolo_v5_decoded_v1") == 0);
    s_input_width = static_cast<int>(json_number(manifest, "input_width", 0));
    s_input_height = static_cast<int>(json_number(manifest, "input_height", 0));
    s_pad_value = static_cast<int>(json_number(manifest, "pad_value", 114));
    s_score_threshold = json_number(manifest, "score_threshold", 0.25f);
    s_nms_iou = json_number(manifest, "nms_iou", 0.65f);
    s_max_detections = static_cast<int>(json_number(manifest, "max_detections", 20));
    s_letterbox = resize && strcmp(resize, "letterbox") == 0;
    bool valid_config = supported_algorithm && normalization && strcmp(normalization, "divide_255") == 0 &&
                        layout && strcmp(layout, "NHWC") == 0 && color && strcmp(color, "RGB") == 0 &&
                        s_input_width >= 32 && s_input_width <= 640 && s_input_height >= 32 && s_input_height <= 640 &&
                        s_pad_value >= 0 && s_pad_value <= 255 && s_score_threshold >= 0 && s_score_threshold <= 1 &&
                        s_nms_iou >= 0 && s_nms_iou <= 1 && s_max_detections > 0 && s_max_detections <= 20 &&
                        ((s_classifier && resize && strcmp(resize, "stretch") == 0) || (!s_classifier && s_letterbox));
    if (!valid_config || !parse_labels(labels_data, header.labels_size)) {
        cJSON_Delete(manifest);
        ESP_LOGE(TAG, "Unsupported model manifest or invalid labels");
        return ESP_ERR_NOT_SUPPORTED;
    }
    cJSON_Delete(manifest);

    s_model = tflite::GetModel(model_data);
    if (!s_model || s_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Unsupported TFLite schema version");
        return ESP_ERR_NOT_SUPPORTED;
    }

    static tflite::MicroMutableOpResolver<15> resolver;
    if (!add_model_operators(resolver)) return ESP_FAIL;
    s_tensor_arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kArenaBytes,
                                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_tensor_arena) {
        ESP_LOGE(TAG, "Cannot allocate %u-byte tensor arena", static_cast<unsigned>(kArenaBytes));
        return ESP_ERR_NO_MEM;
    }
    s_interpreter = new (std::nothrow) tflite::MicroInterpreter(s_model, resolver, s_tensor_arena, kArenaBytes);
    if (!s_interpreter) return ESP_ERR_NO_MEM;
    if (s_interpreter->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed; check model operators and increase tensor arena if needed");
        return ESP_FAIL;
    }

    if (s_interpreter->inputs().size() != 1 || s_interpreter->outputs().size() != 1) {
        ESP_LOGE(TAG, "Expected exactly one model input and one output");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_input = s_interpreter->input(0);
    s_output = s_interpreter->output(0);
    if (!s_input || !s_output ||
        s_input->dims->size != 4 || s_input->dims->data[0] != 1 ||
        s_input->dims->data[1] != s_input_height || s_input->dims->data[2] != s_input_width ||
        s_input->dims->data[3] != 3 || s_input->type != kTfLiteInt8 || s_input->params.scale <= 0) {
        ESP_LOGE(TAG, "Expected one NHWC [1,%d,%d,3] int8 input; got incompatible tensor", s_input_height, s_input_width);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_classifier) {
        if (s_output->dims->size < 2 || s_output->dims->data[0] != 1 ||
            s_output->dims->data[s_output->dims->size - 1] != static_cast<int>(s_label_count)) return ESP_ERR_INVALID_SIZE;
    } else if (s_output->type != kTfLiteInt8 || s_output->dims->size != 3 ||
               s_output->dims->data[0] != 1 || s_output->dims->data[2] != static_cast<int>(s_label_count) + 5) {
        ESP_LOGE(TAG, "Expected decoded Swift-YOLO output [1,N,5+classes]");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Model %s, task=%s, input=%dx%d int8 scale=%.9g zero=%d, output type=%d dims rank=%d",
             s_model_name, s_classifier ? "classification" : "detection",
             s_input_width, s_input_height, s_input->params.scale, s_input->params.zero_point,
             static_cast<int>(s_output->type), s_output->dims->size);
    char output_shape[96] = {};
    size_t shape_used = 0;
    for (int i = 0; i < s_output->dims->size && shape_used < sizeof(output_shape) - 1; ++i) {
        int written = snprintf(output_shape + shape_used, sizeof(output_shape) - shape_used,
                               "%s%d", i ? "x" : "", s_output->dims->data[i]);
        if (written < 0) break;
        shape_used += static_cast<size_t>(written);
    }
    ESP_LOGI(TAG, "Output shape=%s scale=%.9g zero=%d; score threshold=%.3f, NMS IoU=%.3f",
             output_shape, s_output->params.scale, s_output->params.zero_point,
             s_score_threshold, s_nms_iou);
    ESP_LOGI(TAG, "TFLM tensor arena used: %u / %u bytes; PSRAM free: %u bytes",
             static_cast<unsigned>(s_interpreter->arena_used_bytes()), static_cast<unsigned>(kArenaBytes),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    ESP_LOGI(TAG, "Labels:");
    for (size_t i = 0; i < s_label_count; ++i) ESP_LOGI(TAG, "  %u: %s", static_cast<unsigned>(i), s_labels[i]);
    return ESP_OK;
}

esp_err_t model_runner_infer_rgb565(const uint8_t *rgb565, int width, int height,
                                    model_result_t *result, int64_t *inference_us)
{
    if (s_espdl && s_classifier && s_hand_gesture) {
        if (!result || !inference_us) return ESP_ERR_INVALID_ARG;
        model_result_t hands{};
        int64_t detect_us = 0;
        esp_err_t ret = espdl_runner_infer_rgb565(rgb565, width, height, &hands, &detect_us);
        if (ret != ESP_OK) return ret;
        memset(result, 0, sizeof(*result));
        *inference_us = detect_us;
        if (hands.count == 0) {
            return ESP_OK;
        }
        for (size_t i = 0; i < hands.count && result->count < 20; ++i) {
            const int crop[4] = {hands.items[i].x1, hands.items[i].y1, hands.items[i].x2, hands.items[i].y2};
            if (crop[2] <= crop[0] || crop[3] <= crop[1]) continue;
            model_result_t classification{};
            int64_t classify_us = 0;
            ret = espdl_classifier_infer_crop(rgb565, width, height, crop, &classification, &classify_us);
            if (ret != ESP_OK) return ret;
            *inference_us += classify_us;
            if (classification.count) {
                model_detection_t item = classification.items[0];
                item.x1 = crop[0]; item.y1 = crop[1]; item.x2 = crop[2]; item.y2 = crop[3];
                result->items[result->count++] = item;
            }
        }
        return ESP_OK;
    }
    if (s_espdl) return espdl_runner_infer_rgb565(rgb565, width, height, result, inference_us);
    if (!result || !inference_us || !s_interpreter) return ESP_ERR_INVALID_STATE;
    memset(result, 0, sizeof(*result));
    esp_err_t ret = fill_input(rgb565, width, height);
    if (ret != ESP_OK) return ret;
    int64_t start = esp_timer_get_time();
    if (s_interpreter->Invoke() != kTfLiteOk) return ESP_FAIL;
    *inference_us = esp_timer_get_time() - start;
    return s_classifier ? decode_classification(result) : decode_detection(width, height, result);
}

const char *model_runner_label(int index)
{
    return index >= 0 && static_cast<size_t>(index) < s_label_count ? s_labels[index] : "?";
}

int model_runner_is_classifier(void)
{
    return s_classifier ? 1 : 0;
}

int model_runner_is_hand_gesture(void)
{
    return s_hand_gesture ? 1 : 0;
}

int model_runner_needs_upright_input(void)
{
    return s_hand_gesture || s_yolo11_heads;
}
