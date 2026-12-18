#include "display.h"

#include <stddef.h>
#include <stdint.h>

#include "board_config.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "driver/ppa.h"
#include "esp_lcd_jd9365.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"

static const char *TAG = "display";
static esp_lcd_panel_handle_t s_panel;
static ppa_client_handle_t s_ppa_client;
static uint16_t *s_render_buffer;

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
    dpi_cfg.num_fbs = 2;
    jd9365_vendor_config_t vendor_cfg = {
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

    s_render_buffer = heap_caps_aligned_alloc(64,
                                               (size_t)BOARD_PREVIEW_WIDTH * BOARD_PREVIEW_HEIGHT * sizeof(*s_render_buffer),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_render_buffer) {
        return ESP_ERR_NO_MEM;
    }
    const ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_cfg, &s_ppa_client),
                        TAG,
                        "PPA SRM init failed");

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
    ESP_LOGI(TAG, "Preview window: %dx%d at (%d,%d), source=%dx%d, rotation=180",
             BOARD_PREVIEW_WIDTH, BOARD_PREVIEW_HEIGHT, BOARD_PREVIEW_X, BOARD_PREVIEW_Y,
             BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT);
    return ESP_OK;
}

esp_err_t display_draw_rgb565(const uint8_t *rgb565, int image_width, int image_height)
{
    if (!s_panel || !rgb565 || image_width != BOARD_CAMERA_WIDTH ||
        image_height != BOARD_CAMERA_HEIGHT || !s_render_buffer || !s_ppa_client) {
        return ESP_ERR_INVALID_ARG;
    }

    const ppa_srm_oper_config_t rotate_cfg = {
        .in = {
            .buffer = rgb565,
            .pic_w = BOARD_CAMERA_WIDTH,
            .pic_h = BOARD_CAMERA_HEIGHT,
            .block_w = BOARD_CAMERA_WIDTH,
            .block_h = BOARD_CAMERA_HEIGHT,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = s_render_buffer,
            .buffer_size = (size_t)BOARD_PREVIEW_WIDTH * BOARD_PREVIEW_HEIGHT * 2,
            .pic_w = BOARD_PREVIEW_WIDTH,
            .pic_h = BOARD_PREVIEW_HEIGHT,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_180,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mirror_x = false,
        .mirror_y = false,
        .rgb_swap = false,
        .byte_swap = false,
        .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t ret = ppa_do_scale_rotate_mirror(s_ppa_client, &rotate_cfg);
    if (ret != ESP_OK) {
        return ret;
    }

    return esp_lcd_panel_draw_bitmap(s_panel,
                                     BOARD_PREVIEW_X,
                                     BOARD_PREVIEW_Y,
                                     BOARD_PREVIEW_X + BOARD_PREVIEW_WIDTH,
                                     BOARD_PREVIEW_Y + BOARD_PREVIEW_HEIGHT,
                                     s_render_buffer);
}
