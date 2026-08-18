#include "app/camera_app.h"
#include "esp_check.h"

void app_main(void)
{
    ESP_ERROR_CHECK(camera_app_start());
}
