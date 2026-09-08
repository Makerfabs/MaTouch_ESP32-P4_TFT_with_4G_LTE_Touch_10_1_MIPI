# Firmware mode: 0 = complete water-meter frame capture,
# 1 = integer + dial water-meter OCR.
set(DIGIT_APP_MODE 1 CACHE STRING "0=water-meter capture, 1=water-meter OCR")


set(COMPONENT_SOURCES
    "main.c"
    "app/camera_app.c"
    "board/display.c"
    "drivers/jpeg_codec.c"
    "drivers/usb_serial.c"
    "drivers/uvc_camera.c"
    "middleware/frame_pipeline.c")
set(COMPONENT_REQUIREMENTS usb_host_uvc esp_lcd esp_lcd_jd9365 esp_driver_jpeg driver nvs_flash)
set(COMPONENT_EMBED_FILES)

if(DIGIT_APP_MODE EQUAL 0)
    list(APPEND COMPONENT_SOURCES "app/dataset_capture.c")
elseif(DIGIT_APP_MODE EQUAL 1)
    list(APPEND COMPONENT_SOURCES "app/local_meter_ocr.cpp")
    list(APPEND COMPONENT_REQUIREMENTS esp_timer esp-tflite-micro)
    list(APPEND COMPONENT_EMBED_FILES "model/meter_digits_int8.tflite")
    if(DIGIT_APP_MODE EQUAL 1)
        list(APPEND COMPONENT_SOURCES "app/roi_config.c" "app/roi_calibration.c")
        list(APPEND COMPONENT_EMBED_FILES "model/meter_dial_int8.tflite")
    endif()
else()
    message(FATAL_ERROR "DIGIT_APP_MODE must be 0 (water-meter capture) or 1 (water-meter OCR)")
endif()

idf_component_register(SRCS ${COMPONENT_SOURCES}
                    INCLUDE_DIRS "." "app" "board" "drivers" "middleware"
                    REQUIRES ${COMPONENT_REQUIREMENTS}
                    EMBED_FILES ${COMPONENT_EMBED_FILES})

target_compile_definitions(${COMPONENT_LIB} PRIVATE DIGIT_APP_MODE=${DIGIT_APP_MODE})
