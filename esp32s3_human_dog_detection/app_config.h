#pragma once

#include <stdint.h>
#include "esp_camera.h"

// ==============================================================================
// WI-FI CREDENTIALS & NETWORK SETTINGS
// ==============================================================================
#define ENABLE_WIFI                true               // Set to true to connect to Wi-Fi
#define WIFI_SSID                  "xyz"   // Enter your 2.4GHz Wi-Fi Name
#define WIFI_PASSWORD              "00000002"        // Enter your Wi-Fi Password
#define WIFI_CONNECT_TIMEOUT_MS    25000              // 25s router connection timeout before retry
#define AP_SSID                    "ESP32-AI-Vision"  // SoftAP Hotspot SSID
#define AP_PASSWORD                "12345678"         // SoftAP Hotspot Password

// DHCP Mode (Recommended for Fiber/AirFiber Routers):
// Lets router officially issue and route the IP via DHCP without ARP drops.
#define USE_STATIC_IP              false
#define STATIC_IP                  192, 168, 31, 150  // Used only if USE_STATIC_IP is true
#define STATIC_GATEWAY             192, 168, 31, 1
#define STATIC_SUBNET              255, 255, 255, 0
#define STATIC_DNS                 192, 168, 31, 1

// ==============================================================================
// BACKEND SERVER & REAL-TIME ALERT UPLOAD CONFIGURATION
// ==============================================================================
#define DEVICE_ID                  "Unit 1"           // Display Name for this camera unit (shown in apps & notifications)
#define BACKEND_SERVER_URL         "https://visiongaurd-ai-server.onrender.com/api/v1/alerts" // Render Cloud HTTPS endpoint
#define ALERT_COOLDOWN_MS          15000              // 15 seconds cooldown between alerts to prevent spamming
#define ALERT_QUEUE_SIZE           4                  // Buffer depth for asynchronous upload queue
#define ALERT_TASK_STACK_SIZE      (8 * 1024)
#define ALERT_TASK_PRIO            3

// Network Alert Payload for FreeRTOS Queue
struct AlertPayload {
    char device_id[32];
    char label[16];           // "HUMAN", "DOG", "TIGER", "BEAR", "MULTI"
    float confidence;
    char vision_mode[8];      // "DAY" or "NIGHT"
    uint32_t timestamp_ms;
    uint8_t* jpeg_buf;        // PSRAM-allocated snapshot buffer
    size_t jpeg_len;          // JPEG buffer length in bytes
};

// ==============================================================================
// VISION MODE & ON-DEVICE STANDALONE OPERATION
// ==============================================================================
#define MODE_DAY_VISION            0                  // Daylight / High-Vibrancy RGB Color Mode
#define MODE_NIGHT_VISION          1                  // NoIR / IR 850nm/940nm Grayscale & Silhouette Mode
#define ACTIVE_VISION_MODE         MODE_DAY_VISION    // 100% On-Device Standalone (Day or Night)

// External Separate ESP32-CAM Module for Night Vision
#define ENABLE_EXTERNAL_NIGHT_CAM  true               // true = Night Vision switches to separate ESP32-CAM over Wi-Fi
#define NIGHT_CAM_IP               "192.168.31.151"   // Default IP of your separate Night-Vision ESP32-CAM
#define NIGHT_CAM_CAPTURE_PATH     "/capture"         // Standard CameraWebServer JPEG capture endpoint (port 80)
#define IR_ILLUMINATOR_PIN         -1                 // Optional GPIO to switch IR Illuminator ON in Night mode (-1 to disable)
#define LDR_SENSOR_PIN             3                  // Digital LDR light sensor input pin (GPIO 3, safe from camera/PSRAM)

// Hardware Alert Pins (Works 100% standalone with zero laptop required)
#define ENABLE_STANDALONE_ALERTS   true               // Enable physical LED/Buzzer alerts on target detection
#define ALARM_BUZZER_PIN           1                  // Optional external active buzzer / relay pin (-1 to disable)

// ==============================================================================
// SYSTEM & TIMING CONFIGURATION
// ==============================================================================
#define INFERENCE_INTERVAL_MS      350                // Dynamic inference rate (~3 inferences/sec)
#define CAMERA_FPS_TARGET          20                 // Stream target rate (Core 0)
#define STREAM_TASK_STACK_SIZE     (8 * 1024)
#define INFERENCE_TASK_STACK_SIZE  (12 * 1024)

// Priority (0 = lowest, configMAX_PRIORITIES-1 = highest)
#define CAMERA_TASK_PRIO           5
#define INFERENCE_TASK_PRIO        4

// ==============================================================================
// CAMERA ACQUISITION RESOLUTION
// ==============================================================================
#define CAM_PIXEL_FORMAT           PIXFORMAT_JPEG
#define CAM_FRAME_SIZE             FRAMESIZE_VGA      // 640x480 (4x higher clarity than QVGA)
#define CAM_WIDTH                  640
#define CAM_HEIGHT                 480
#define CAM_FB_COUNT               2                  // Double buffering for smooth DMA

// ==============================================================================
// TFLITE MICRO TENSOR CONFIGURATION
// ==============================================================================
// High-efficiency input resolution for ESP32-S3 Xtensa Vector Unit (ESP-NN)
// 128x128x3 (RGB888 INT8 quantized: -128 to 127) - High-Accuracy MobileNetV2
#define MODEL_INPUT_WIDTH          128
#define MODEL_INPUT_HEIGHT         128
#define MODEL_INPUT_CHANNELS       3
#define MODEL_INPUT_ELEMENTS       (MODEL_INPUT_WIDTH * MODEL_INPUT_HEIGHT * MODEL_INPUT_CHANNELS)

// Tensor Arena: Allocated in Octal PSRAM with 16-byte alignment
#define TENSOR_ARENA_SIZE          (2048 * 1024)      // 2MB in Octal PSRAM (supports MobileNetV2 INT8)

// Detection Thresholds (balanced 45% threshold across all classes)
#define CONFIDENCE_THRESHOLD_HUMAN 0.45f
#define CONFIDENCE_THRESHOLD_DOG   0.45f
#define CONFIDENCE_THRESHOLD_TIGER 0.45f
#define CONFIDENCE_THRESHOLD_BEAR  0.45f

// Detection State Enumeration
enum DetectionResult {
    DETECTION_NONE  = 0,
    DETECTION_HUMAN = 1,
    DETECTION_DOG   = 2,
    DETECTION_TIGER = 3,
    DETECTION_BEAR  = 4,
    DETECTION_MULTI = 5
};

struct InferenceMetrics {
    DetectionResult result;
    float human_confidence;
    float dog_confidence;
    float tiger_confidence;
    float bear_confidence;
    uint32_t preprocess_time_ms;
    uint32_t inference_time_ms;
    uint32_t total_pipeline_ms;
};
