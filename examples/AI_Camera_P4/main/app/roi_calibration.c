#include "roi_calibration.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>

#include "app/roi_config.h"
#include "board/board_config.h"
#include "driver/jpeg_encode.h"
#include "drivers/usb_serial.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define CALIBRATION_LINE_MAX 256
#define CALIBRATION_STACK 4096
#define CALIBRATION_JPEG_MAX (512 * 1024)

typedef struct __attribute__((packed)) {
    char magic[4];
    uint32_t sequence;
    uint32_t jpeg_len;
    uint32_t crc32;
} calibration_packet_header_t;

static const char *TAG = "roi_calibration";
static jpeg_encoder_handle_t s_encoder;
static uint8_t *s_frame_buffer;
static size_t s_frame_buffer_size;
static uint8_t *s_jpeg_buffer;
static size_t s_jpeg_buffer_size;
static SemaphoreHandle_t s_request_lock;
static SemaphoreHandle_t s_tx_lock;
static SemaphoreHandle_t s_frame_ready;
static SemaphoreHandle_t s_slot_free;
static bool s_calibration_active;
static bool s_frame_requested;
static uint32_t s_sequence;

static uint32_t crc32_bytes(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xffffffffU;
    for (size_t index = 0; index < length; index++) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xedb88320U & (-(int32_t)(crc & 1U)));
    }
    return ~crc;
}

static void send_text(const char *text)
{
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    usb_serial_write_all(text, strlen(text), pdMS_TO_TICKS(1000));
    usb_serial_wait_tx_done(pdMS_TO_TICKS(1000));
    xSemaphoreGive(s_tx_lock);
}

static bool parse_u32(const char *text, uint32_t *value)
{
    unsigned long parsed = 0;
    char trailing = 0;
    if (!text || !value || sscanf(text, "%lu %c", &parsed, &trailing) != 1 || parsed > UINT32_MAX) return false;
    *value = (uint32_t)parsed;
    return true;
}

static bool parse_set_roi(char *line, water_roi_config_t *config)
{
    char *cursor = line;
    char *end = NULL;
    long values[21];
    for (int index = 0; index < 21; index++) {
        values[index] = strtol(cursor, &end, 10);
        if (end == cursor || values[index] < 0 || values[index] > 100000) return false;
        cursor = end;
    }
    while (*cursor == ' ' || *cursor == '\t') cursor++;
    if (*cursor != '\0' || values[0] != 1) return false;
    roi_rect_t *rects = (roi_rect_t *)config;
    for (int index = 0; index < ROI_CONFIG_COUNT; index++) {
        rects[index].x = (int)values[1 + index * 4];
        rects[index].y = (int)values[2 + index * 4];
        rects[index].width = (int)values[3 + index * 4];
        rects[index].height = (int)values[4 + index * 4];
    }
    return roi_config_validate(config, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
}

static void calibration_rx_task(void *context)
{
    (void)context;
    char line[CALIBRATION_LINE_MAX];
    size_t line_length = 0;
    while (true) {
        uint8_t byte = 0;
        if (usb_serial_read_byte(&byte, pdMS_TO_TICKS(100)) <= 0) continue;
        if (byte == '\r' || byte == '\n') {
            if (line_length > 0) {
                line[line_length] = '\0';
                if (strcmp(line, "CALIBRATE") == 0) {
                    xSemaphoreTake(s_request_lock, portMAX_DELAY);
                    s_calibration_active = true;
                    xSemaphoreGive(s_request_lock);
                    send_text("CALIBRATE_READY\n");
                } else if (strcmp(line, "CALIBRATE_EXIT") == 0) {
                    xSemaphoreTake(s_request_lock, portMAX_DELAY);
                    s_calibration_active = false;
                    s_frame_requested = false;
                    xSemaphoreGive(s_request_lock);
                    send_text("CALIBRATE_DONE\n");
                } else if (strncmp(line, "GET_FRAME ", 10) == 0) {
                    uint32_t sequence = 0;
                    if (!parse_u32(line + 10, &sequence)) {
                        send_text("FRAME_ERROR invalid_sequence\n");
                    } else {
                        xSemaphoreTake(s_request_lock, portMAX_DELAY);
                        /* GET_FRAME is also an implicit entry into calibration.
                         * This makes the first GUI click reliable even when the
                         * initial CALIBRATE response was lost while UART0 was
                         * opening or the board was rebooting. */
                        bool accepted = !s_frame_requested;
                        if (accepted) {
                            s_calibration_active = true;
                            s_sequence = sequence;
                            s_frame_requested = true;
                        }
                        xSemaphoreGive(s_request_lock);
                        if (accepted) {
                            char ack[48];
                            snprintf(ack, sizeof(ack), "FRAME_READY %lu\n", (unsigned long)sequence);
                            send_text(ack);
                        } else send_text("FRAME_ERROR not_ready\n");
                    }
                } else if (strncmp(line, "SET_ROI ", 8) == 0) {
                    water_roi_config_t config;
                    if (!parse_set_roi(line + 8, &config) || roi_config_save(&config) != ESP_OK) {
                        send_text("ROI_ERROR invalid_config\n");
                    } else {
                        send_text("ROI_OK 1\n");
                    }
                } else if (strcmp(line, "GET_ROI") == 0) {
                    water_roi_config_t config;
                    if (roi_config_get(&config) == ESP_OK) {
                        const roi_rect_t *rects = (const roi_rect_t *)&config;
                        char response[256];
                        int offset = snprintf(response, sizeof(response), "ROI 1");
                        for (int index = 0; index < ROI_CONFIG_COUNT; index++) {
                            offset += snprintf(response + offset, sizeof(response) - (size_t)offset,
                                               " %d %d %d %d", rects[index].x, rects[index].y,
                                               rects[index].width, rects[index].height);
                        }
                        snprintf(response + offset, sizeof(response) - (size_t)offset, "\n");
                        send_text(response);
                    }
                }
            }
            line_length = 0;
        } else if (line_length + 1 < sizeof(line)) {
            line[line_length++] = (char)byte;
        } else line_length = 0;
    }
}

static void calibration_tx_task(void *context)
{
    (void)context;
    const jpeg_encode_cfg_t cfg = {
        .height = BOARD_CAMERA_HEIGHT, .width = BOARD_CAMERA_WIDTH,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = BOARD_CAPTURE_JPEG_QUALITY,
    };
    while (true) {
        xSemaphoreTake(s_frame_ready, portMAX_DELAY);
        uint32_t jpeg_length = 0;
        esp_err_t ret = jpeg_encoder_process(s_encoder, &cfg, s_frame_buffer, s_frame_buffer_size,
                                              s_jpeg_buffer, s_jpeg_buffer_size, &jpeg_length);
        if (ret == ESP_OK && jpeg_length > 0) {
            calibration_packet_header_t header = {
                .magic = {'M', 'T', 'R', '1'}, .sequence = s_sequence,
                .jpeg_len = jpeg_length, .crc32 = crc32_bytes(s_jpeg_buffer, jpeg_length),
            };
            /* UART0 carries both console text and the binary JPEG. Mute logs
             * only for this packet; keeping them disabled globally would also
             * hide the normal OCR results after calibration. */
            esp_log_level_set("*", ESP_LOG_NONE);
            xSemaphoreTake(s_tx_lock, portMAX_DELAY);
            ret = usb_serial_write_all(&header, sizeof(header), pdMS_TO_TICKS(10000));
            if (ret == ESP_OK) ret = usb_serial_write_all(s_jpeg_buffer, jpeg_length, pdMS_TO_TICKS(10000));
            if (ret == ESP_OK) ret = usb_serial_wait_tx_done(pdMS_TO_TICKS(10000));
            xSemaphoreGive(s_tx_lock);
            esp_log_level_set("*", ESP_LOG_INFO);
        }
        if (ret != ESP_OK) send_text("FRAME_ERROR encode\n");
        xSemaphoreGive(s_slot_free);
    }
}

esp_err_t roi_calibration_init(void)
{
    const jpeg_encode_engine_cfg_t engine_cfg = {.timeout_ms = 1000};
    ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&engine_cfg, &s_encoder), TAG, "JPEG encoder init failed");
    const jpeg_encode_memory_alloc_cfg_t input_cfg = {.buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER};
    const jpeg_encode_memory_alloc_cfg_t output_cfg = {.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER};
    size_t frame_length = (size_t)BOARD_CAMERA_WIDTH * BOARD_CAMERA_HEIGHT * 2;
    s_frame_buffer = jpeg_alloc_encoder_mem(frame_length, &input_cfg, &s_frame_buffer_size);
    s_jpeg_buffer = jpeg_alloc_encoder_mem(CALIBRATION_JPEG_MAX, &output_cfg, &s_jpeg_buffer_size);
    if (!s_frame_buffer || !s_jpeg_buffer || s_frame_buffer_size < frame_length) return ESP_ERR_NO_MEM;
    s_request_lock = xSemaphoreCreateMutex();
    s_tx_lock = xSemaphoreCreateMutex();
    s_frame_ready = xSemaphoreCreateBinary();
    s_slot_free = xSemaphoreCreateBinary();
    if (!s_request_lock || !s_tx_lock || !s_frame_ready || !s_slot_free) return ESP_ERR_NO_MEM;
    xSemaphoreGive(s_slot_free);
    ESP_RETURN_ON_ERROR(usb_serial_init(), TAG, "UART0 init failed");
    if (xTaskCreate(calibration_rx_task, "roi_cal_rx", CALIBRATION_STACK, NULL, 4, NULL) != pdPASS ||
        xTaskCreate(calibration_tx_task, "roi_cal_tx", CALIBRATION_STACK, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "runtime ROI calibration ready on UART0");
    return ESP_OK;
}

void roi_calibration_submit_rgb565(const uint8_t *rgb565_data, int image_width, int image_height)
{
    if (!rgb565_data || image_width != BOARD_CAMERA_WIDTH || image_height != BOARD_CAMERA_HEIGHT ||
        xSemaphoreTake(s_slot_free, 0) != pdTRUE) return;
    xSemaphoreTake(s_request_lock, portMAX_DELAY);
    bool requested = s_calibration_active && s_frame_requested;
    if (requested) s_frame_requested = false;
    xSemaphoreGive(s_request_lock);
    if (!requested) { xSemaphoreGive(s_slot_free); return; }
#if BOARD_CAMERA_IMAGE_ROTATE_180
    for (int y = 0; y < image_height; y++) {
        const uint8_t *source = rgb565_data + (size_t)y * image_width * 2;
        uint8_t *destination = s_frame_buffer + (size_t)(image_height - 1 - y) * image_width * 2;
        for (int x = 0; x < image_width; x++) {
            destination[(image_width - 1 - x) * 2] = source[x * 2];
            destination[(image_width - 1 - x) * 2 + 1] = source[x * 2 + 1];
        }
    }
#else
    memcpy(s_frame_buffer, rgb565_data, (size_t)image_width * image_height * 2);
#endif
    xSemaphoreGive(s_frame_ready);
}
