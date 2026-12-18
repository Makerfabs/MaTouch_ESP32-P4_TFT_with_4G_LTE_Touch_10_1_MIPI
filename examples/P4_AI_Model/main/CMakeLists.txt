if(CONFIG_ESPDL_COMPILE_STRIP)
    message(FATAL_ERROR "Disable CONFIG_ESPDL_COMPILE_STRIP for interchangeable ESP-DL model packages")
endif()

idf_component_register(
    SRCS
        "main.c"
        "app/camera_app.cpp"
        "app/model_runner.cpp"
        "app/espdl_runner.cpp"
        "app/espdl_classifier.cpp"
        "board/display.c"
        "drivers/jpeg_codec.c"
        "drivers/uvc_camera.c"
    INCLUDE_DIRS "." "app" "board" "drivers"
    REQUIRES
        usb_host_uvc
        esp_lcd
        esp_lcd_jd9365
        esp_driver_jpeg
        esp_driver_ppa
        esp_timer
        esp_partition
        driver
        esp-tflite-micro
        esp-dl
        json
        mbedtls
)
