idf_component_register(
    SRCS
        "main.c"
        "app/camera_app.c"
        "board/display.c"
        "drivers/jpeg_codec.c"
        "drivers/uvc_camera.c"
    INCLUDE_DIRS "." "app" "board" "drivers"
    REQUIRES usb_host_uvc esp_lcd esp_lcd_jd9365 esp_driver_jpeg esp_driver_ppa driver)
