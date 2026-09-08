#include "jpeg_codec.h"

#include <string.h>

#include "driver/jpeg_decode.h"
#include "esp_check.h"

static jpeg_decoder_handle_t s_decoder;
static uint8_t *s_decoder_input;
static size_t s_decoder_input_size;
static uint8_t *s_rgb565;
static size_t s_rgb565_size;

esp_err_t jpeg_codec_init(int image_width, int image_height)
{
    const jpeg_decode_engine_cfg_t decoder_cfg = {.timeout_ms = 100};
    ESP_RETURN_ON_ERROR(jpeg_new_decoder_engine(&decoder_cfg, &s_decoder), "jpeg_codec", "Decoder init failed");
    const jpeg_decode_memory_alloc_cfg_t input_cfg = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    s_decoder_input = jpeg_alloc_decoder_mem(512 * 1024, &input_cfg, &s_decoder_input_size);
    const jpeg_decode_memory_alloc_cfg_t output_cfg = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    s_rgb565 = jpeg_alloc_decoder_mem((size_t)image_width * image_height * 2, &output_cfg, &s_rgb565_size);
    if (!s_decoder_input || !s_rgb565 || s_rgb565_size < (size_t)image_width * image_height * 2) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t jpeg_codec_decode_mjpeg(const uint8_t *jpeg, size_t jpeg_len,
                                  uint8_t **rgb565, size_t *rgb565_len)
{
    if (!s_decoder || !jpeg || !rgb565 || !rgb565_len || jpeg_len > s_decoder_input_size) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_decoder_input, jpeg, jpeg_len);
    const jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t decoded_size = 0;
    ESP_RETURN_ON_ERROR(jpeg_decoder_process(s_decoder, &cfg, s_decoder_input, jpeg_len,
                                             s_rgb565, s_rgb565_size, &decoded_size),
                        "jpeg_codec", "MJPEG decode failed");
    *rgb565 = s_rgb565;
    *rgb565_len = decoded_size;
    return ESP_OK;
}
