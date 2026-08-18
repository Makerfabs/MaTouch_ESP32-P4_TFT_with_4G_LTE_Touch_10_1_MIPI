# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Reuse only the JD9365 MIPI-DSI panel driver from the board examples.
set(EXTRA_COMPONENT_DIRS
    "D:/bobo/File/MaTouch_ESP32-P4_TFT_with_4G_LTE_Touch_10_1_MIPI-main/MaTouch_ESP32-P4_TFT_with_4G_LTE_Touch_10_1_MIPI-main/examples/idf/common_components/esp_lcd_jd9365")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(AI_Camera_P4)
