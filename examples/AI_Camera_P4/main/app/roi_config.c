#include "roi_config.h"

#include <stdio.h>
#include <stdint.h>
#include "app_mode.h"
#include "board/board_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define ROI_CONFIG_NAMESPACE "meter_roi"
#define ROI_CONFIG_VERSION 1

static water_roi_config_t s_config;
static SemaphoreHandle_t s_lock;

static water_roi_config_t default_config(void)
{
    return (water_roi_config_t){
        .integer = {BOARD_WATER_INTEGER_ROI_X, BOARD_WATER_INTEGER_ROI_Y,
                    BOARD_WATER_INTEGER_ROI_WIDTH, BOARD_WATER_INTEGER_ROI_HEIGHT},
        .dial_01 = {BOARD_WATER_DIAL_01_ROI_X, BOARD_WATER_DIAL_01_ROI_Y,
                    BOARD_WATER_DIAL_01_ROI_WIDTH, BOARD_WATER_DIAL_01_ROI_HEIGHT},
        .dial_001 = {BOARD_WATER_DIAL_001_ROI_X, BOARD_WATER_DIAL_001_ROI_Y,
                     BOARD_WATER_DIAL_001_ROI_WIDTH, BOARD_WATER_DIAL_001_ROI_HEIGHT},
        .dial_0001 = {BOARD_WATER_DIAL_0001_ROI_X, BOARD_WATER_DIAL_0001_ROI_Y,
                      BOARD_WATER_DIAL_0001_ROI_WIDTH, BOARD_WATER_DIAL_0001_ROI_HEIGHT},
        .dial_00001 = {BOARD_WATER_DIAL_00001_ROI_X, BOARD_WATER_DIAL_00001_ROI_Y,
                       BOARD_WATER_DIAL_00001_ROI_WIDTH, BOARD_WATER_DIAL_00001_ROI_HEIGHT},
    };
}

static roi_rect_t *rect_at(water_roi_config_t *config, int index)
{
    return ((roi_rect_t *)config) + index;
}

bool roi_config_validate(const water_roi_config_t *config, int image_width, int image_height)
{
    if (!config || image_width <= 1 || image_height <= 1) return false;
    for (int index = 0; index < ROI_CONFIG_COUNT; index++) {
        const roi_rect_t *roi = rect_at((water_roi_config_t *)config, index);
        if (roi->x < 0 || roi->y < 0 || roi->width <= 1 || roi->height <= 1 ||
            roi->x + roi->width > image_width || roi->y + roi->height > image_height) return false;
    }
    return true;
}

esp_err_t roi_config_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    s_config = default_config();
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(ROI_CONFIG_NAMESPACE, NVS_READONLY, &handle);
    if (ret != ESP_OK) return ESP_OK;
    uint8_t version = 0;
    if (nvs_get_u8(handle, "version", &version) == ESP_OK && version == ROI_CONFIG_VERSION) {
        bool valid = true;
        for (int index = 0; index < ROI_CONFIG_COUNT; index++) {
            roi_rect_t *roi = rect_at(&s_config, index);
            char key[8];
            int32_t value = 0;
            snprintf(key, sizeof(key), "r%dx", index); valid &= nvs_get_i32(handle, key, &value) == ESP_OK; roi->x = value;
            snprintf(key, sizeof(key), "r%dy", index); valid &= nvs_get_i32(handle, key, &value) == ESP_OK; roi->y = value;
            snprintf(key, sizeof(key), "r%dw", index); valid &= nvs_get_i32(handle, key, &value) == ESP_OK; roi->width = value;
            snprintf(key, sizeof(key), "r%dh", index); valid &= nvs_get_i32(handle, key, &value) == ESP_OK; roi->height = value;
        }
        if (!valid || !roi_config_validate(&s_config, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT)) {
            s_config = default_config();
        }
    }
    nvs_close(handle);
    return ESP_OK;
}

esp_err_t roi_config_get(water_roi_config_t *config)
{
    if (!config || !s_lock) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *config = s_config;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t roi_config_save(const water_roi_config_t *config)
{
    if (!config || !roi_config_validate(config, BOARD_CAMERA_WIDTH, BOARD_CAMERA_HEIGHT)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t ret = nvs_open(ROI_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) return ret;
    ret = nvs_set_u8(handle, "version", ROI_CONFIG_VERSION);
    for (int index = 0; ret == ESP_OK && index < ROI_CONFIG_COUNT; index++) {
        const roi_rect_t *roi = rect_at((water_roi_config_t *)config, index);
        char key[8];
        snprintf(key, sizeof(key), "r%dx", index); ret = nvs_set_i32(handle, key, roi->x);
        snprintf(key, sizeof(key), "r%dy", index); if (ret == ESP_OK) ret = nvs_set_i32(handle, key, roi->y);
        snprintf(key, sizeof(key), "r%dw", index); if (ret == ESP_OK) ret = nvs_set_i32(handle, key, roi->width);
        snprintf(key, sizeof(key), "r%dh", index); if (ret == ESP_OK) ret = nvs_set_i32(handle, key, roi->height);
    }
    if (ret == ESP_OK) ret = nvs_commit(handle);
    nvs_close(handle);
    if (ret == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = *config;
        xSemaphoreGive(s_lock);
    }
    return ret;
}

esp_err_t roi_config_reset(void)
{
    water_roi_config_t config = default_config();
    return roi_config_save(&config);
}
