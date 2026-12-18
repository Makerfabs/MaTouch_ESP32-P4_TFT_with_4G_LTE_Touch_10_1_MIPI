#include "app/camera_app.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "p4_ai";

void app_main(void)
{
    esp_err_t ret = camera_app_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Application startup failed: %s", esp_err_to_name(ret));
        return;
    }
}
