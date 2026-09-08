#pragma once

#include "driver/gpio.h"

#define BOARD_CAMERA_WIDTH 640
#define BOARD_CAMERA_HEIGHT 480
#define BOARD_LCD_WIDTH 800
#define BOARD_LCD_HEIGHT 1280
#define BOARD_LCD_BACKLIGHT_GPIO GPIO_NUM_23

/* The LCD panel presents the camera upright after a 180 degree panel
 * rotation. Apply the same orientation to images used for training and OCR. */
#define BOARD_CAMERA_IMAGE_ROTATE_180 1

/* Fixed crop used by the 512x160 five-digit training images. */
#define BOARD_DIGIT_ROI_X      64
#define BOARD_DIGIT_ROI_Y      160
#define BOARD_DIGIT_ROI_WIDTH  512
#define BOARD_DIGIT_ROI_HEIGHT 160

/* First deployment uses calibrated ROIs in the upright 640x480 camera image.
 * Replace these five values with a representative labelled frame before
 * flashing. Each dial ROI must enclose exactly one decimal dial. */
#define BOARD_WATER_INTEGER_ROI_X      229
#define BOARD_WATER_INTEGER_ROI_Y      118
#define BOARD_WATER_INTEGER_ROI_WIDTH  186
#define BOARD_WATER_INTEGER_ROI_HEIGHT 46

#define BOARD_WATER_DIAL_01_ROI_X      422
#define BOARD_WATER_DIAL_01_ROI_Y      172
#define BOARD_WATER_DIAL_01_ROI_WIDTH  91
#define BOARD_WATER_DIAL_01_ROI_HEIGHT 102
#define BOARD_WATER_DIAL_001_ROI_X      396
#define BOARD_WATER_DIAL_001_ROI_Y      263
#define BOARD_WATER_DIAL_001_ROI_WIDTH  87
#define BOARD_WATER_DIAL_001_ROI_HEIGHT 94
#define BOARD_WATER_DIAL_0001_ROI_X      321
#define BOARD_WATER_DIAL_0001_ROI_Y      310
#define BOARD_WATER_DIAL_0001_ROI_WIDTH  87
#define BOARD_WATER_DIAL_0001_ROI_HEIGHT 91
#define BOARD_WATER_DIAL_00001_ROI_X      233
#define BOARD_WATER_DIAL_00001_ROI_Y      301
#define BOARD_WATER_DIAL_00001_ROI_WIDTH  88
#define BOARD_WATER_DIAL_00001_ROI_HEIGHT 91

/* Hardware JPEG encoder quality: 1 is lowest and 100 is highest. */
#define BOARD_CAPTURE_JPEG_QUALITY 80
