#include "display.h"

#include <stdbool.h>
#include <string.h>

#include "board_config.h"
#include "app_mode.h"
#include "app/roi_config.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_lcd_jd9365.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "display";
static esp_lcd_panel_handle_t s_panel;
static uint8_t *s_lcd_framebuffers[2];
static int s_lcd_framebuffer_index;

#define DISPLAY_ROI_BORDER_PIXELS 3
#define DISPLAY_YELLOW_RGB565     0xffe0
#define DISPLAY_BLACK_RGB565      0x0000
#define DISPLAY_GREEN_RGB565      0x07e0
#define DISPLAY_OCR_DIGIT_WIDTH   36
#define DISPLAY_OCR_DIGIT_HEIGHT  64
#define DISPLAY_OCR_SEGMENT_WIDTH 6
#define DISPLAY_OCR_DIGIT_GAP     8

static portMUX_TYPE s_ocr_reading_lock = portMUX_INITIALIZER_UNLOCKED;
#define DISPLAY_WATER_READING_LENGTH 10
static char s_ocr_reading[DISPLAY_WATER_READING_LENGTH + 1];
static bool s_ocr_reading_valid;

enum {
    DISPLAY_SEGMENT_TOP = 1 << 0,
    DISPLAY_SEGMENT_UPPER_RIGHT = 1 << 1,
    DISPLAY_SEGMENT_LOWER_RIGHT = 1 << 2,
    DISPLAY_SEGMENT_BOTTOM = 1 << 3,
    DISPLAY_SEGMENT_LOWER_LEFT = 1 << 4,
    DISPLAY_SEGMENT_UPPER_LEFT = 1 << 5,
    DISPLAY_SEGMENT_MIDDLE = 1 << 6,
};

static const uint8_t s_digit_segments[10] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66,
    0x6d, 0x7d, 0x07, 0x7f, 0x6f,
};

static void display_fill_rect(uint16_t *pixels, int x, int y, int width, int height, uint16_t color)
{
    for (int row = y; row < y + height; row++) {
        for (int column = x; column < x + width; column++) {
            pixels[row * BOARD_LCD_WIDTH + column] = color;
        }
    }
}

static void display_draw_digit_segments(uint16_t *pixels, int x, int y, uint8_t segments)
{
    const int thickness = DISPLAY_OCR_SEGMENT_WIDTH;
    const int half_height = DISPLAY_OCR_DIGIT_HEIGHT / 2;
    const int horizontal_width = DISPLAY_OCR_DIGIT_WIDTH - 2 * thickness;
    const int vertical_height = half_height - thickness;

    if (segments & DISPLAY_SEGMENT_TOP) {
        display_fill_rect(pixels, x + thickness, y, horizontal_width, thickness, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_MIDDLE) {
        display_fill_rect(pixels, x + thickness, y + half_height - thickness / 2,
                          horizontal_width, thickness, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_BOTTOM) {
        display_fill_rect(pixels, x + thickness, y + DISPLAY_OCR_DIGIT_HEIGHT - thickness,
                          horizontal_width, thickness, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_UPPER_LEFT) {
        display_fill_rect(pixels, x, y + thickness, thickness, vertical_height, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_UPPER_RIGHT) {
        display_fill_rect(pixels, x + DISPLAY_OCR_DIGIT_WIDTH - thickness, y + thickness,
                          thickness, vertical_height, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_LOWER_LEFT) {
        display_fill_rect(pixels, x, y + half_height + thickness / 2,
                          thickness, vertical_height, DISPLAY_GREEN_RGB565);
    }
    if (segments & DISPLAY_SEGMENT_LOWER_RIGHT) {
        display_fill_rect(pixels, x + DISPLAY_OCR_DIGIT_WIDTH - thickness,
                          y + half_height + thickness / 2,
                          thickness, vertical_height, DISPLAY_GREEN_RGB565);
    }
}

static void display_draw_ocr_overlay(uint8_t *framebuffer, int image_x, int image_y)
{
    char reading[sizeof(s_ocr_reading)];
    bool valid;
    portENTER_CRITICAL(&s_ocr_reading_lock);
    valid = s_ocr_reading_valid;
    memcpy(reading, s_ocr_reading, sizeof(reading));
    portEXIT_CRITICAL(&s_ocr_reading_lock);

    if (!valid) {
        return;
    }

    if (reading[5] == '.') {
        const int digit_count = 9;
        const int dot_width = 10;
        const int content_width = digit_count * DISPLAY_OCR_DIGIT_WIDTH +
                                  8 * DISPLAY_OCR_DIGIT_GAP + dot_width;
        const int box_padding = 10;
        const int box_width = content_width + 2 * box_padding;
        const int box_height = DISPLAY_OCR_DIGIT_HEIGHT + 2 * box_padding;
        const int box_x = image_x + (BOARD_CAMERA_WIDTH - box_width) / 2;
        const int box_y = image_y + 12;
        const int first_x = box_x + box_padding;
        uint16_t *pixels = (uint16_t *)framebuffer;
        display_fill_rect(pixels, box_x, box_y, box_width, box_height, DISPLAY_BLACK_RGB565);
        /* Framebuffer coordinates are counter-rotated, so draw the final
         * fractional digit first and the leftmost integer digit last. */
        for (int index = 0; index < 4; index++) {
            uint8_t segments = s_digit_segments[reading[9 - index] - '0'];
            uint8_t rotated = 0;
            if (segments & DISPLAY_SEGMENT_TOP) rotated |= DISPLAY_SEGMENT_BOTTOM;
            if (segments & DISPLAY_SEGMENT_UPPER_RIGHT) rotated |= DISPLAY_SEGMENT_LOWER_LEFT;
            if (segments & DISPLAY_SEGMENT_LOWER_RIGHT) rotated |= DISPLAY_SEGMENT_UPPER_LEFT;
            if (segments & DISPLAY_SEGMENT_BOTTOM) rotated |= DISPLAY_SEGMENT_TOP;
            if (segments & DISPLAY_SEGMENT_LOWER_LEFT) rotated |= DISPLAY_SEGMENT_UPPER_RIGHT;
            if (segments & DISPLAY_SEGMENT_UPPER_LEFT) rotated |= DISPLAY_SEGMENT_LOWER_RIGHT;
            if (segments & DISPLAY_SEGMENT_MIDDLE) rotated |= DISPLAY_SEGMENT_MIDDLE;
            display_draw_digit_segments(pixels, first_x + index *
                                        (DISPLAY_OCR_DIGIT_WIDTH + DISPLAY_OCR_DIGIT_GAP),
                                        box_y + box_padding, rotated);
        }
        const int dot_x = first_x + 4 * (DISPLAY_OCR_DIGIT_WIDTH + DISPLAY_OCR_DIGIT_GAP);
        display_fill_rect(pixels, dot_x, box_y + box_padding, 6, 6, DISPLAY_GREEN_RGB565);
        for (int index = 0; index < 5; index++) {
            uint8_t segments = s_digit_segments[reading[4 - index] - '0'];
            uint8_t rotated = 0;
            if (segments & DISPLAY_SEGMENT_TOP) rotated |= DISPLAY_SEGMENT_BOTTOM;
            if (segments & DISPLAY_SEGMENT_UPPER_RIGHT) rotated |= DISPLAY_SEGMENT_LOWER_LEFT;
            if (segments & DISPLAY_SEGMENT_LOWER_RIGHT) rotated |= DISPLAY_SEGMENT_UPPER_LEFT;
            if (segments & DISPLAY_SEGMENT_BOTTOM) rotated |= DISPLAY_SEGMENT_TOP;
            if (segments & DISPLAY_SEGMENT_LOWER_LEFT) rotated |= DISPLAY_SEGMENT_UPPER_RIGHT;
            if (segments & DISPLAY_SEGMENT_UPPER_LEFT) rotated |= DISPLAY_SEGMENT_LOWER_RIGHT;
            if (segments & DISPLAY_SEGMENT_MIDDLE) rotated |= DISPLAY_SEGMENT_MIDDLE;
            display_draw_digit_segments(pixels, dot_x + dot_width + DISPLAY_OCR_DIGIT_GAP + index *
                                        (DISPLAY_OCR_DIGIT_WIDTH + DISPLAY_OCR_DIGIT_GAP),
                                        box_y + box_padding, rotated);
        }
        return;
    }

    const int content_width = 5 * DISPLAY_OCR_DIGIT_WIDTH +
                              4 * DISPLAY_OCR_DIGIT_GAP;
    const int box_padding = 10;
    const int box_width = content_width + 2 * box_padding;
    const int box_height = DISPLAY_OCR_DIGIT_HEIGHT + 2 * box_padding;
    const int box_x = image_x + (BOARD_CAMERA_WIDTH - box_width) / 2;
    const int box_y = image_y + 12;
    uint16_t *pixels = (uint16_t *)framebuffer;
    display_fill_rect(pixels, box_x, box_y, box_width, box_height, DISPLAY_BLACK_RGB565);
    for (int index = 0; index < 5; index++) {
        /* The panel scanout is rotated 180 degrees. Counter-rotate both the
         * digit order and the seven-segment geometry in the framebuffer. */
        const uint8_t segments = s_digit_segments[reading[4 - index] - '0'];
        uint8_t rotated_segments = 0;
        if (segments & DISPLAY_SEGMENT_TOP) rotated_segments |= DISPLAY_SEGMENT_BOTTOM;
        if (segments & DISPLAY_SEGMENT_UPPER_RIGHT) rotated_segments |= DISPLAY_SEGMENT_LOWER_LEFT;
        if (segments & DISPLAY_SEGMENT_LOWER_RIGHT) rotated_segments |= DISPLAY_SEGMENT_UPPER_LEFT;
        if (segments & DISPLAY_SEGMENT_BOTTOM) rotated_segments |= DISPLAY_SEGMENT_TOP;
        if (segments & DISPLAY_SEGMENT_LOWER_LEFT) rotated_segments |= DISPLAY_SEGMENT_UPPER_RIGHT;
        if (segments & DISPLAY_SEGMENT_UPPER_LEFT) rotated_segments |= DISPLAY_SEGMENT_LOWER_RIGHT;
        if (segments & DISPLAY_SEGMENT_MIDDLE) rotated_segments |= DISPLAY_SEGMENT_MIDDLE;
        display_draw_digit_segments(pixels,
                           box_x + box_padding + index *
                               (DISPLAY_OCR_DIGIT_WIDTH + DISPLAY_OCR_DIGIT_GAP),
                           box_y + box_padding,
                           rotated_segments);
    }
}

static void display_draw_roi_overlay(uint8_t *framebuffer, int image_x, int image_y)
{
#if DIGIT_APP_MODE == DIGIT_APP_MODE_WATER_OCR
    water_roi_config_t config;
    if (roi_config_get(&config) != ESP_OK) return;
    const roi_rect_t *rois[] = {&config.integer, &config.dial_01, &config.dial_001,
                                &config.dial_0001, &config.dial_00001};
    uint16_t *pixels = (uint16_t *)framebuffer;
    for (size_t index = 0; index < sizeof(rois) / sizeof(rois[0]); index++) {
        /* Inference uses an upright copy of the camera image, while this
         * framebuffer contains the raw image and the panel rotates it at
         * scanout. Convert upright ROI coordinates back to raw coordinates
         * so the visible yellow boxes match the pixels used by the models. */
        const int left = image_x + BOARD_CAMERA_WIDTH - rois[index]->x - rois[index]->width;
        const int top = image_y + BOARD_CAMERA_HEIGHT - rois[index]->y - rois[index]->height;
        const int right = left + rois[index]->width;
        const int bottom = top + rois[index]->height;
        for (int y = top; y < bottom; y++) {
            for (int x = left; x < right; x++) {
                if (y < top + DISPLAY_ROI_BORDER_PIXELS || y >= bottom - DISPLAY_ROI_BORDER_PIXELS ||
                    x < left + DISPLAY_ROI_BORDER_PIXELS || x >= right - DISPLAY_ROI_BORDER_PIXELS) {
                    pixels[y * BOARD_LCD_WIDTH + x] = DISPLAY_YELLOW_RGB565;
                }
            }
        }
    }
    return;
#else
    const int left = image_x + BOARD_DIGIT_ROI_X;
    const int top = image_y + BOARD_DIGIT_ROI_Y;
    const int right = left + BOARD_DIGIT_ROI_WIDTH;
    const int bottom = top + BOARD_DIGIT_ROI_HEIGHT;
    uint16_t *pixels = (uint16_t *)framebuffer;
    for (int y = top; y < bottom; y++) {
        for (int x = left; x < right; x++) {
            if (y < top + DISPLAY_ROI_BORDER_PIXELS || y >= bottom - DISPLAY_ROI_BORDER_PIXELS ||
                x < left + DISPLAY_ROI_BORDER_PIXELS || x >= right - DISPLAY_ROI_BORDER_PIXELS) {
                pixels[y * BOARD_LCD_WIDTH + x] = DISPLAY_YELLOW_RGB565;
            }
        }
    }
#endif
}

void display_set_ocr_reading(const char *reading)
{
    bool valid = reading != NULL;
    if (valid) {
        for (int index = 0; index < 5; index++) {
            if (reading[index] < '0' || reading[index] > '9') {
                valid = false;
                break;
            }
        }
        if (reading[5] != '\0') {
            valid = false;
        }
    }

    portENTER_CRITICAL(&s_ocr_reading_lock);
    if (valid) {
        memcpy(s_ocr_reading, reading, 6);
        s_ocr_reading_valid = true;
    } else {
        s_ocr_reading[0] = '\0';
        s_ocr_reading_valid = false;
    }
    portEXIT_CRITICAL(&s_ocr_reading_lock);
}

void display_set_water_reading(const char *reading)
{
    bool valid = reading != NULL && reading[5] == '.' &&
                 reading[DISPLAY_WATER_READING_LENGTH] == '\0';
    if (valid) {
        for (int index = 0; index < DISPLAY_WATER_READING_LENGTH; index++) {
            if (index != 5 && (reading[index] < '0' || reading[index] > '9')) {
                valid = false;
                break;
            }
        }
    }
    portENTER_CRITICAL(&s_ocr_reading_lock);
    if (valid) {
        memcpy(s_ocr_reading, reading, sizeof(s_ocr_reading));
        s_ocr_reading_valid = true;
    } else {
        s_ocr_reading[0] = '\0';
        s_ocr_reading_valid = false;
    }
    portEXIT_CRITICAL(&s_ocr_reading_lock);
}

void display_clear_ocr_reading(void)
{
    display_set_ocr_reading(NULL);
}

esp_err_t display_init(void)
{
    static esp_ldo_channel_handle_t dsi_phy_ldo;
    const esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = 3,
        .voltage_mv = 2500,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &dsi_phy_ldo), TAG, "DSI LDO init failed");

    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = 2,
        .lane_bit_rate_mbps = 1500,
    };
    esp_lcd_dsi_bus_handle_t dsi_bus;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus), TAG, "DSI bus init failed");

    const esp_lcd_dbi_io_config_t dbi_cfg = JD9365_PANEL_IO_DBI_CONFIG();
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &io), TAG, "DBI IO init failed");

    esp_lcd_dpi_panel_config_t dpi_cfg = JD9365_800_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB565);
    /* Draw into the inactive framebuffer so the MIPI scanout never sees a
     * partially copied camera frame or partially drawn ROI border. */
    dpi_cfg.num_fbs = 2;
    const jd9365_vendor_config_t vendor_cfg = {
        .mipi_config = {
            .dsi_bus = dsi_bus,
            .dpi_config = &dpi_cfg,
            .lane_num = 2,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = ESP_LCD_COLOR_SPACE_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9365(io, &panel_cfg, &s_panel), TAG, "Panel init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "Panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "Panel configuration failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "Panel enable failed");
    void *framebuffer0 = NULL;
    void *framebuffer1 = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel,
                                                            2,
                                                            &framebuffer0,
                                                            &framebuffer1),
                        TAG,
                        "LCD framebuffer unavailable");
    s_lcd_framebuffers[0] = (uint8_t *)framebuffer0;
    s_lcd_framebuffers[1] = (uint8_t *)framebuffer1;
    s_lcd_framebuffer_index = 0;

    const ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel_cfg = {
        .gpio_num = BOARD_LCD_BACKLIGHT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 1023,
        .hpoint = 0,
        .flags.output_invert = 1,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), TAG, "Backlight timer init failed");
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel_cfg), TAG, "Backlight channel init failed");
    ESP_LOGI(TAG, "MIPI display initialized (%dx%d RGB565)", BOARD_LCD_WIDTH, BOARD_LCD_HEIGHT);
    ESP_LOGI(TAG, "Yellow ROI overlay enabled: camera=(%d,%d %dx%d), lcd=(%d,%d)",
             BOARD_DIGIT_ROI_X,
             BOARD_DIGIT_ROI_Y,
             BOARD_DIGIT_ROI_WIDTH,
             BOARD_DIGIT_ROI_HEIGHT,
             (BOARD_LCD_WIDTH - BOARD_CAMERA_WIDTH) / 2 + BOARD_DIGIT_ROI_X,
             (BOARD_LCD_HEIGHT - BOARD_CAMERA_HEIGHT) / 2 + BOARD_DIGIT_ROI_Y);
    return ESP_OK;
}

esp_err_t display_draw_rgb565(const uint8_t *rgb565, int image_width, int image_height)
{
    if (!s_panel || !rgb565 || image_width <= 0 || image_height <= 0 ||
        image_width != BOARD_CAMERA_WIDTH || image_height != BOARD_CAMERA_HEIGHT ||
        !s_lcd_framebuffers[0] || !s_lcd_framebuffers[1]) {
        return ESP_ERR_INVALID_ARG;
    }
    const int x = (BOARD_LCD_WIDTH - image_width) / 2;
    const int y = (BOARD_LCD_HEIGHT - image_height) / 2;
    int next_framebuffer = s_lcd_framebuffer_index ^ 1;
    uint8_t *framebuffer = s_lcd_framebuffers[next_framebuffer];
    for (int row = 0; row < image_height; row++) {
        memcpy(framebuffer + ((size_t)(y + row) * BOARD_LCD_WIDTH + x) * 2,
               rgb565 + (size_t)row * image_width * 2,
               (size_t)image_width * 2);
    }
    display_draw_roi_overlay(framebuffer, x, y);
    display_draw_ocr_overlay(framebuffer, x, y);
    esp_err_t ret = esp_lcd_panel_draw_bitmap(s_panel,
                                               x,
                                               y,
                                               x + image_width,
                                               y + image_height,
                                               framebuffer + ((size_t)y * BOARD_LCD_WIDTH + x) * 2);
    if (ret == ESP_OK) {
        s_lcd_framebuffer_index = next_framebuffer;
    }
    return ret;
}
