#include "dataset_capture.h"

#include <stdio.h>
#include <string.h>

#include "board/board_config.h"
#include "app/app_mode.h"
#include "driver/jpeg_encode.h"
#include "drivers/usb_serial.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define CAPTURE_LINE_MAX_LEN       32
#define CAPTURE_RX_TASK_STACK_SIZE 4096
#define CAPTURE_TX_TASK_STACK_SIZE 4096
#define CAPTURE_TASK_PRIORITY      4
#define CAPTURE_WRITE_TIMEOUT_MS   10000
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
#define CAPTURE_JPEG_MAX_BYTES     (512 * 1024)
#else
#define CAPTURE_JPEG_MAX_BYTES     (256 * 1024)
#endif

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
#define CAPTURE_IMAGE_WIDTH        BOARD_CAMERA_WIDTH
#define CAPTURE_IMAGE_HEIGHT       BOARD_CAMERA_HEIGHT
#else
#define CAPTURE_IMAGE_WIDTH        BOARD_DIGIT_ROI_WIDTH
#define CAPTURE_IMAGE_HEIGHT       BOARD_DIGIT_ROI_HEIGHT
#endif

typedef struct __attribute__((packed)) {
    char magic[4];
    uint32_t sequence;
    uint32_t jpeg_len;
    uint32_t crc32;
} capture_packet_header_t;

typedef struct __attribute__((packed)) {
    char magic[4];
    uint32_t sequence;
} capture_ack_packet_t;

static const char *TAG = "dataset_capture";
static jpeg_encoder_handle_t s_encoder;
static uint8_t *s_roi_buffer;
static size_t s_roi_buffer_size;
static uint8_t *s_jpeg_buffer;
static size_t s_jpeg_buffer_size;
static SemaphoreHandle_t s_request_mutex;
static SemaphoreHandle_t s_frame_ready;
static SemaphoreHandle_t s_capture_slot_free;
static bool s_request_pending;
static uint32_t s_request_sequence;
static uint32_t s_frame_sequence;

static uint32_t capture_crc32(const uint8_t *data, size_t data_len)
{
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < data_len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xedb88320U & (-(int32_t)(crc & 1U)));
        }
    }
    return ~crc;
}

static bool capture_parse_command(const char *line, uint32_t *sequence)
{
    unsigned long value = 0;
    char trailing = '\0';
    if (sscanf(line, "CAPTURE %lu %c", &value, &trailing) != 1 || value > UINT32_MAX) {
        return false;
    }
    *sequence = (uint32_t)value;
    return true;
}

static bool capture_take_request(uint32_t *sequence)
{
    if (!sequence || xSemaphoreTake(s_request_mutex, 0) != pdTRUE) {
        return false;
    }
    bool pending = s_request_pending;
    if (pending) {
        *sequence = s_request_sequence;
        s_request_pending = false;
    }
    xSemaphoreGive(s_request_mutex);
    return pending;
}

static esp_err_t capture_write_all(const void *data, size_t data_len)
{
    return usb_serial_write_all(data, data_len, pdMS_TO_TICKS(CAPTURE_WRITE_TIMEOUT_MS));
}

static void capture_rx_task(void *context)
{
    (void)context;
    char line[CAPTURE_LINE_MAX_LEN];
    size_t line_len = 0;
    while (true) {
        uint8_t byte = 0;
        if (usb_serial_read_byte(&byte, pdMS_TO_TICKS(100)) <= 0) {
            continue;
        }
        if (byte == '\r' || byte == '\n') {
            if (line_len > 0) {
                line[line_len] = '\0';
                uint32_t sequence = 0;
                if (capture_parse_command(line, &sequence)) {
                    const capture_ack_packet_t ack = {
                        .magic = {'M', 'T', 'A', '1'},
                        .sequence = sequence,
                    };
                    if (capture_write_all(&ack, sizeof(ack)) == ESP_OK) {
                        usb_serial_wait_tx_done(pdMS_TO_TICKS(1000));
                        if (xSemaphoreTake(s_request_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                            s_request_sequence = sequence;
                            s_request_pending = true;
                            xSemaphoreGive(s_request_mutex);
                        }
                    }
                }
            }
            line_len = 0;
        } else if (line_len + 1 < sizeof(line)) {
            line[line_len++] = (char)byte;
        } else {
            line_len = 0;
        }
    }
}

static void capture_tx_task(void *context)
{
    (void)context;
    const jpeg_encode_cfg_t cfg = {
        .height = CAPTURE_IMAGE_HEIGHT,
        .width = CAPTURE_IMAGE_WIDTH,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = BOARD_CAPTURE_JPEG_QUALITY,
    };

    while (true) {
        xSemaphoreTake(s_frame_ready, portMAX_DELAY);

        uint32_t jpeg_len = 0;
        esp_err_t ret = jpeg_encoder_process(s_encoder,
                                             &cfg,
                                             s_roi_buffer,
                                             s_roi_buffer_size,
                                             s_jpeg_buffer,
                                             s_jpeg_buffer_size,
                                             &jpeg_len);
        if (ret == ESP_OK && jpeg_len > 0) {
            capture_packet_header_t header = {
                .magic = {'M', 'T', 'R', '1'},
                .sequence = s_frame_sequence,
                .jpeg_len = jpeg_len,
                .crc32 = capture_crc32(s_jpeg_buffer, jpeg_len),
            };
            ret = capture_write_all(&header, sizeof(header));
            if (ret == ESP_OK) {
                ret = capture_write_all(s_jpeg_buffer, jpeg_len);
            }
            if (ret == ESP_OK) {
                ret = usb_serial_wait_tx_done(pdMS_TO_TICKS(CAPTURE_WRITE_TIMEOUT_MS));
            }
        }

        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "captured seq=%lu image=%dx%d jpeg=%lu",
                     (unsigned long)s_frame_sequence,
                     CAPTURE_IMAGE_WIDTH,
                     CAPTURE_IMAGE_HEIGHT,
                     (unsigned long)jpeg_len);
        } else {
            ESP_LOGW(TAG, "capture failed: %s", esp_err_to_name(ret));
        }
        xSemaphoreGive(s_capture_slot_free);
    }
}

esp_err_t dataset_capture_init(void)
{
    if (CAPTURE_IMAGE_WIDTH <= 1 || CAPTURE_IMAGE_HEIGHT <= 1 ||
        CAPTURE_IMAGE_WIDTH > BOARD_CAMERA_WIDTH ||
        CAPTURE_IMAGE_HEIGHT > BOARD_CAMERA_HEIGHT) {
        return ESP_ERR_INVALID_SIZE;
    }

    const jpeg_encode_engine_cfg_t engine_cfg = {.timeout_ms = 1000};
    ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&engine_cfg, &s_encoder), TAG, "JPEG encoder init failed");
    const jpeg_encode_memory_alloc_cfg_t input_cfg = {.buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER};
    const jpeg_encode_memory_alloc_cfg_t output_cfg = {.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER};
    size_t roi_len = (size_t)CAPTURE_IMAGE_WIDTH * CAPTURE_IMAGE_HEIGHT * 2;
    s_roi_buffer = jpeg_alloc_encoder_mem(roi_len, &input_cfg, &s_roi_buffer_size);
    s_jpeg_buffer = jpeg_alloc_encoder_mem(CAPTURE_JPEG_MAX_BYTES, &output_cfg, &s_jpeg_buffer_size);
    if (!s_roi_buffer || !s_jpeg_buffer || s_roi_buffer_size < roi_len) {
        return ESP_ERR_NO_MEM;
    }

    s_request_mutex = xSemaphoreCreateMutex();
    s_frame_ready = xSemaphoreCreateBinary();
    s_capture_slot_free = xSemaphoreCreateBinary();
    if (!s_request_mutex || !s_frame_ready || !s_capture_slot_free) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_capture_slot_free);

    ESP_RETURN_ON_ERROR(usb_serial_init(), TAG, "UART0 init failed");

    if (xTaskCreate(capture_rx_task, "capture_rx", CAPTURE_RX_TASK_STACK_SIZE, NULL,
                    CAPTURE_TASK_PRIORITY, NULL) != pdPASS ||
        xTaskCreate(capture_tx_task, "capture_tx", CAPTURE_TX_TASK_STACK_SIZE, NULL,
                    CAPTURE_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UART0 capture ready at 115200; send CAPTURE <sequence> (%dx%d)",
             CAPTURE_IMAGE_WIDTH, CAPTURE_IMAGE_HEIGHT);
    /* UART0 is also the ESP-IDF console. Suppress log text before sending a
     * binary JPEG packet, otherwise another task can corrupt its payload. */
    esp_log_level_set("*", ESP_LOG_NONE);
    return ESP_OK;
}

void dataset_capture_submit_rgb565(const uint8_t *rgb565_data, int image_width, int image_height)
{
    if (!rgb565_data || image_width != BOARD_CAMERA_WIDTH || image_height != BOARD_CAMERA_HEIGHT ||
        xSemaphoreTake(s_capture_slot_free, 0) != pdTRUE) {
        return;
    }

    uint32_t sequence = 0;
    if (!capture_take_request(&sequence)) {
        xSemaphoreGive(s_capture_slot_free);
        return;
    }

#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_CAPTURE
#if BOARD_CAMERA_IMAGE_ROTATE_180
    for (int y = 0; y < CAPTURE_IMAGE_HEIGHT; y++) {
        const uint8_t *source = rgb565_data + (size_t)y * image_width * 2;
        uint8_t *destination = s_roi_buffer +
                               (size_t)(CAPTURE_IMAGE_HEIGHT - 1 - y) * CAPTURE_IMAGE_WIDTH * 2;
        for (int x = 0; x < CAPTURE_IMAGE_WIDTH; x++) {
            destination[(CAPTURE_IMAGE_WIDTH - 1 - x) * 2] = source[x * 2];
            destination[(CAPTURE_IMAGE_WIDTH - 1 - x) * 2 + 1] = source[x * 2 + 1];
        }
    }
#else
    for (int y = 0; y < CAPTURE_IMAGE_HEIGHT; y++) {
        const uint8_t *source = rgb565_data + (size_t)y * image_width * 2;
        memcpy(s_roi_buffer + (size_t)y * CAPTURE_IMAGE_WIDTH * 2,
               source, (size_t)CAPTURE_IMAGE_WIDTH * 2);
    }
#endif
#else
    for (int y = 0; y < BOARD_DIGIT_ROI_HEIGHT; y++) {
        const uint8_t *source = rgb565_data +
                                ((size_t)(BOARD_DIGIT_ROI_Y + y) * image_width + BOARD_DIGIT_ROI_X) * 2;
#if BOARD_CAMERA_IMAGE_ROTATE_180
        uint8_t *destination = s_roi_buffer +
                               (size_t)(BOARD_DIGIT_ROI_HEIGHT - 1 - y) * BOARD_DIGIT_ROI_WIDTH * 2;
        for (int x = 0; x < BOARD_DIGIT_ROI_WIDTH; x++) {
            destination[(BOARD_DIGIT_ROI_WIDTH - 1 - x) * 2] = source[x * 2];
            destination[(BOARD_DIGIT_ROI_WIDTH - 1 - x) * 2 + 1] = source[x * 2 + 1];
        }
#else
        memcpy(s_roi_buffer + (size_t)y * BOARD_DIGIT_ROI_WIDTH * 2,
               source,
               (size_t)BOARD_DIGIT_ROI_WIDTH * 2);
#endif
    }
#endif
    s_frame_sequence = sequence;
    xSemaphoreGive(s_frame_ready);
}
