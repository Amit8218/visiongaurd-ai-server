#pragma once

// ==============================================================================
// ESP32-S3 Camera Pin Map
// Compatible with popular ESP32-S3 CAM boards (Freenove ESP32-S3 WROOM CAM,
// Seeed Studio XIAO ESP32S3 Sense, and AI-Thinker ESP32-S3 CAM)
// ==============================================================================

// Defaulting to Freenove ESP32-S3 WROOM CAM / Standard ESP32-S3 DVP pinout
#define CAM_PIN_PWDN    -1
#define CAM_PIN_RESET   -1
#define CAM_PIN_XCLK    15
#define CAM_PIN_SIOD    4
#define CAM_PIN_SIOC    5

#define CAM_PIN_D7      16
#define CAM_PIN_D6      17
#define CAM_PIN_D5      18
#define CAM_PIN_D4      12
#define CAM_PIN_D3      10
#define CAM_PIN_D2      8
#define CAM_PIN_D1      9
#define CAM_PIN_D0      11

#define CAM_PIN_VSYNC   6
#define CAM_PIN_HREF    7
#define CAM_PIN_PCLK    13

// LED Indicator pin (active high or low depending on board)
#define LED_PIN         2
