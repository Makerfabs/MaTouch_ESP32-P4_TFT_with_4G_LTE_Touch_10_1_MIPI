#pragma once

#define DIGIT_APP_MODE_WATER_CAPTURE 0
#define DIGIT_APP_MODE_WATER_OCR 1

#ifndef DIGIT_APP_MODE
#error "DIGIT_APP_MODE must be defined by main/CMakeLists.txt"
#endif

#if DIGIT_APP_MODE != DIGIT_APP_MODE_WATER_CAPTURE && DIGIT_APP_MODE != DIGIT_APP_MODE_WATER_OCR
#error "DIGIT_APP_MODE must be 0 (water capture) or 1 (water OCR)"
#endif
