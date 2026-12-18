#pragma once

#include "driver/gpio.h"

#define BOARD_CAMERA_WIDTH 640
#define BOARD_CAMERA_HEIGHT 480
#define BOARD_LCD_WIDTH 800
#define BOARD_LCD_HEIGHT 1280
// Native camera scale; 180 degrees turns the opposite way from the 0-degree trial.
// Panel coordinates differ from the user's physical viewing orientation.
#define BOARD_PREVIEW_WIDTH BOARD_CAMERA_WIDTH
#define BOARD_PREVIEW_HEIGHT BOARD_CAMERA_HEIGHT
#define BOARD_PREVIEW_X ((BOARD_LCD_WIDTH - BOARD_PREVIEW_WIDTH) / 2)
#define BOARD_PREVIEW_Y ((BOARD_LCD_HEIGHT - BOARD_PREVIEW_HEIGHT) / 2)
#if BOARD_PREVIEW_WIDTH > BOARD_LCD_WIDTH || BOARD_PREVIEW_HEIGHT > BOARD_LCD_HEIGHT
#error "Rotated camera preview does not fit the LCD"
#endif
#define BOARD_LCD_BACKLIGHT_GPIO GPIO_NUM_23
