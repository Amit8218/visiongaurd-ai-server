#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"

#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "esp_camera.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "freertos/queue.h"

#include "camera_pins.h"
#include "app_config.h"
#include "image_preprocessor.h"
#include "inference_engine.h"

static const char* TAG = "EDGE_AI_MAIN";
static const char* MULTIPART_BOUNDARY = "----ESP32S3GuardBoundaryXYZ";

// ==============================================================================
// SYNCHRONIZATION & INTER-CORE BUFFERS
// ==============================================================================
static camera_fb_t g_snapshot_fb_meta;
static uint8_t* g_snapshot_psram_buf = nullptr;
static size_t g_snapshot_buf_size = 0;

static uint8_t* g_infer_staging_buf = nullptr;
static camera_fb_t g_infer_fb_meta;

static SemaphoreHandle_t g_snapshot_mutex = nullptr;

// Asynchronous Alert Queue & Wi-Fi Synchronization
static QueueHandle_t g_alert_queue = nullptr;
static EventGroupHandle_t s_wifi_event_group = nullptr;
static const int WIFI_CONNECTED_BIT = BIT0;
static uint32_t s_last_alert_time[6] = {0}; // Cooldown trackers per DetectionResult class

// Inference Engine instance
static InferenceEngine g_inference_engine;

// ==============================================================================
// HARDWARE INITIALIZATION: CAMERA
// ==============================================================================
static esp_err_t init_camera() {
    camera_config_t config;
    memset(&config, 0, sizeof(config));

    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;
    config.pin_d0       = CAM_PIN_D0;
    config.pin_d1       = CAM_PIN_D1;
    config.pin_d2       = CAM_PIN_D2;
    config.pin_d3       = CAM_PIN_D3;
    config.pin_d4       = CAM_PIN_D4;
    config.pin_d5       = CAM_PIN_D5;
    config.pin_d6       = CAM_PIN_D6;
    config.pin_d7       = CAM_PIN_D7;
    config.pin_xclk     = CAM_PIN_XCLK;
    config.pin_pclk     = CAM_PIN_PCLK;
    config.pin_vsync    = CAM_PIN_VSYNC;
    config.pin_href     = CAM_PIN_HREF;
    config.pin_sccb_sda = CAM_PIN_SIOD;
    config.pin_sccb_scl = CAM_PIN_SIOC;
    config.pin_pwdn     = CAM_PIN_PWDN;
    config.pin_reset    = CAM_PIN_RESET;
    config.xclk_freq_hz = 20000000;         // 20MHz master clock
    config.pixel_format = CAM_PIXEL_FORMAT;  // JPEG
    config.frame_size   = CAM_FRAME_SIZE;    // VGA 640x480 (4x higher clarity than QVGA)
    config.jpeg_quality = 10;                // 10: Crisp fine details, minimal compression

    config.fb_count    = CAM_FB_COUNT;       // 2 framebuffers for continuous DMA
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode   = CAMERA_GRAB_LATEST;

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed with error 0x%x", err);
        return err;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        s->set_sharpness(s, 2);       // +2 hardware edge enhancement (tack-sharp details)
        s->set_denoise(s, 1);         // 1: Hardware spatial/temporal noise filter
        s->set_quality(s, 10);        // 10: High JPEG fidelity
        s->set_brightness(s, 1);       // Brightness boost for indoor lighting
        s->set_contrast(s, 1);         // Crisp contrast
        s->set_saturation(s, 2);       // +2: Rich vibrant natural colors (fixes colourless feed)
        s->set_special_effect(s, 0);   // Normal color mode
        s->set_whitebal(s, 1);         // Enable Auto White Balance
        s->set_awb_gain(s, 1);         // Enable AWB Gain
        s->set_wb_mode(s, 0);          // Auto AWB mode
        s->set_exposure_ctrl(s, 1);    // Enable Auto Exposure
        s->set_aec2(s, 1);             // Enable Auto Exposure DSP
        s->set_ae_level(s, 1);         // Target exposure boost (+1)
        s->set_gain_ctrl(s, 1);        // Enable Auto Gain Control
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_4X);
        s->set_bpc(s, 1);              // Black Pixel Correction
        s->set_wpc(s, 1);              // White Pixel Correction
        s->set_raw_gma(s, 1);          // Gamma curve correction (fixes dark shadows)
        s->set_lenc(s, 1);             // Lens shading correction (fixes dark vignetted corners)
        s->set_vflip(s, 1);            // Upright orientation
        s->set_hmirror(s, 0);
    }

    ESP_LOGI(TAG, "Camera initialized successfully.");
    return ESP_OK;
}

static void apply_camera_vision_mode(int mode) {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) return;
    if (mode == MODE_NIGHT_VISION) {
        s->set_special_effect(s, 2);  // 2 = Grayscale (NoIR infrared capture)
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_32X);
        s->set_brightness(s, 2);
        s->set_contrast(s, 2);
        s->set_saturation(s, -2);
        s->set_ae_level(s, 2);
        s->set_raw_gma(s, 1);
        ESP_LOGI(TAG, "Sensor tuned for 🌙 NIGHT-VISION (NoIR Grayscale & 32x Gain)");
    } else {
        s->set_special_effect(s, 0);  // Normal RGB
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_4X);
        s->set_brightness(s, 1);
        s->set_contrast(s, 1);
        s->set_saturation(s, 2);
        s->set_ae_level(s, 1);
        ESP_LOGI(TAG, "Sensor tuned for ☀️ DAY-VISION (Vivid RGB)");
    }
}

// ==============================================================================
// WI-FI & NETWORK ALERT UPLOADER (DECOUPLED CORE 0 TASK)
// ==============================================================================
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wifi_event_group) {
            xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        }
        ESP_LOGW(TAG, "Wi-Fi disconnected. Reconnecting in 3s...");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Wi-Fi Connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        if (s_wifi_event_group) {
            xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        }
    }
}

static void init_wifi(void) {
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = {};
    strncpy((char*)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char*)wifi_config.sta.password, WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Wi-Fi station started. Connecting to '%s'...", WIFI_SSID);
}

void alert_uploader_task(void* pvParameters) {
    ESP_LOGI(TAG, "Alert Uploader Task running on Core %d", xPortGetCoreID());

    AlertPayload alert;
    while (true) {
        if (xQueueReceive(g_alert_queue, &alert, portMAX_DELAY) == pdTRUE) {
            // Wait up to 3 seconds for Wi-Fi if temporarily disconnected
            EventBits_t bits = xEventGroupWaitBits(
                s_wifi_event_group,
                WIFI_CONNECTED_BIT,
                pdFALSE,
                pdTRUE,
                pdMS_TO_TICKS(3000)
            );

            if (!(bits & WIFI_CONNECTED_BIT)) {
                ESP_LOGW(TAG, "Wi-Fi not connected. Dropping alert for %s", alert.label);
                if (alert.jpeg_buf) {
                    heap_caps_free(alert.jpeg_buf);
                    alert.jpeg_buf = nullptr;
                }
                continue;
            }

            char part1[384];
            snprintf(part1, sizeof(part1),
                "--%s\r\n"
                "Content-Disposition: form-data; name=\"metadata\"\r\n"
                "Content-Type: application/json\r\n\r\n"
                "{\"device_id\":\"%s\",\"label\":\"%s\",\"confidence\":%.2f,\"vision_mode\":\"%s\"}\r\n",
                MULTIPART_BOUNDARY, alert.device_id, alert.label, alert.confidence, alert.vision_mode);

            char part2_hdr[256];
            snprintf(part2_hdr, sizeof(part2_hdr),
                "--%s\r\n"
                "Content-Disposition: form-data; name=\"snapshot\"; filename=\"snapshot.jpg\"\r\n"
                "Content-Type: image/jpeg\r\n\r\n",
                MULTIPART_BOUNDARY);

            char footer[128];
            snprintf(footer, sizeof(footer), "\r\n--%s--\r\n", MULTIPART_BOUNDARY);

            size_t total_length = strlen(part1) + strlen(part2_hdr) + alert.jpeg_len + strlen(footer);

            char content_type_hdr[128];
            snprintf(content_type_hdr, sizeof(content_type_hdr), "multipart/form-data; boundary=%s", MULTIPART_BOUNDARY);

            esp_http_client_config_t config = {};
            config.url = BACKEND_SERVER_URL;
            config.method = HTTP_METHOD_POST;
            config.timeout_ms = 6000;

            esp_http_client_handle_t client = esp_http_client_init(&config);
            if (client != NULL) {
                esp_http_client_set_header(client, "Content-Type", content_type_hdr);
                esp_err_t err = esp_http_client_open(client, total_length);
                if (err == ESP_OK) {
                    esp_http_client_write(client, part1, strlen(part1));
                    esp_http_client_write(client, part2_hdr, strlen(part2_hdr));
                    esp_http_client_write(client, (const char*)alert.jpeg_buf, alert.jpeg_len);
                    esp_http_client_write(client, footer, strlen(footer));

                    esp_http_client_fetch_headers(client);
                    int status_code = esp_http_client_get_status_code(client);
                    if (status_code >= 200 && status_code < 300) {
                        ESP_LOGI(TAG, ">>> [ALERT UPLOADED] %s (%.1f%%) pushed to Backend HTTP %d <<<",
                                 alert.label, alert.confidence * 100.0f, status_code);
                    } else {
                        ESP_LOGW(TAG, "Alert upload returned HTTP %d", status_code);
                    }
                } else {
                    ESP_LOGE(TAG, "Failed to connect to backend server (%s): %s", BACKEND_SERVER_URL, esp_err_to_name(err));
                }
                esp_http_client_cleanup(client);
            }

            // Always free buffer
            if (alert.jpeg_buf) {
                heap_caps_free(alert.jpeg_buf);
                alert.jpeg_buf = nullptr;
            }
        }
    }
}

// ==============================================================================
// CORE 0: CAMERA STREAM & CAPTURE TASK
// ==============================================================================
void camera_stream_task(void* pvParameters) {
    ESP_LOGI(TAG, "Camera Stream Task running on Core %d", xPortGetCoreID());

    while (true) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
            if (g_snapshot_psram_buf && g_snapshot_buf_size >= fb->len) {
                memcpy(g_snapshot_psram_buf, fb->buf, fb->len);
                g_snapshot_fb_meta.buf    = g_snapshot_psram_buf;
                g_snapshot_fb_meta.len    = fb->len;
                g_snapshot_fb_meta.width  = fb->width;
                g_snapshot_fb_meta.height = fb->height;
                g_snapshot_fb_meta.format = fb->format;
            }
            xSemaphoreGive(g_snapshot_mutex);
        }

        esp_camera_fb_return(fb);
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

// ==============================================================================
// CORE 1: EDGE-AI INFERENCE TASK (DECOUPLED)
// ==============================================================================
void inference_worker_task(void* pvParameters) {
    ESP_LOGI(TAG, "Edge AI Inference Task running on Core %d", xPortGetCoreID());

    int8_t* tensor_input    = g_inference_engine.GetInputDataPtr();
    const float input_scale = g_inference_engine.GetInputScale();
    const int32_t input_zp  = g_inference_engine.GetInputZeroPoint();
    const int model_w       = g_inference_engine.GetInputWidth();
    const int model_h       = g_inference_engine.GetInputHeight();
    const int model_c       = g_inference_engine.GetInputChannels();

    vTaskDelay(pdMS_TO_TICKS(800));

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(INFERENCE_INTERVAL_MS));

        size_t frame_len = 0;
        if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (g_snapshot_psram_buf && g_snapshot_fb_meta.len > 0 && g_infer_staging_buf) {
                frame_len = g_snapshot_fb_meta.len;
                memcpy(g_infer_staging_buf, g_snapshot_psram_buf, frame_len);
                g_infer_fb_meta.buf    = g_infer_staging_buf;
                g_infer_fb_meta.len    = frame_len;
                g_infer_fb_meta.width  = g_snapshot_fb_meta.width;
                g_infer_fb_meta.height = g_snapshot_fb_meta.height;
                g_infer_fb_meta.format = g_snapshot_fb_meta.format;
            }
            xSemaphoreGive(g_snapshot_mutex);
        }

        if (frame_len == 0) {
            continue;
        }

        int64_t pipeline_start = esp_timer_get_time();
        int64_t preproc_start  = esp_timer_get_time();

        bool preproc_ok = ImagePreprocessor::ResizeJPEGToQuantizedTensor(
            &g_infer_fb_meta,
            tensor_input,
            model_w,
            model_h,
            input_scale,
            input_zp,
            model_c
        );

        if (!preproc_ok) {
            continue;
        }

        int64_t preproc_end = esp_timer_get_time();
        InferenceMetrics metrics;
        metrics.preprocess_time_ms = (uint32_t)((preproc_end - preproc_start) / 1000);

        bool inf_ok = g_inference_engine.RunInference(metrics);
        int64_t pipeline_end = esp_timer_get_time();
        metrics.total_pipeline_ms = (uint32_t)((pipeline_end - pipeline_start) / 1000);

        if (!inf_ok) {
            continue;
        }

        // Standalone Hardware Alerts (Physical LED and optional Buzzer/Relay)
        bool target_detected = (metrics.result != DETECTION_NONE);
        gpio_set_level((gpio_num_t)LED_PIN, target_detected ? 1 : 0);
#if defined(ALARM_BUZZER_PIN) && (ALARM_BUZZER_PIN >= 0)
        gpio_set_level((gpio_num_t)ALARM_BUZZER_PIN, target_detected ? 1 : 0);
#endif

        const char* result_str = "NONE";
        switch (metrics.result) {
            case DETECTION_HUMAN: result_str = "HUMAN_DETECTED"; break;
            case DETECTION_DOG:   result_str = "DOG_DETECTED";   break;
            case DETECTION_TIGER: result_str = "TIGER_DETECTED"; break;
            case DETECTION_BEAR:  result_str = "BEAR_DETECTED";  break;
            case DETECTION_MULTI: result_str = "MULTI_DETECTED"; break;
            case DETECTION_NONE:
            default:              result_str = "NONE";           break;
        }

        ESP_LOGI(TAG, "[ESP32-STANDALONE] >>> STATUS: [%s] | H: %.1f%% | D: %.1f%% | T: %.1f%% | B: %.1f%% | Pipeline: %u ms",
                 result_str,
                 metrics.human_confidence * 100.0f,
                 metrics.dog_confidence   * 100.0f,
                 metrics.tiger_confidence * 100.0f,
                 metrics.bear_confidence  * 100.0f,
                 metrics.total_pipeline_ms);

        // Decoupled Background Network Alert Upload with Cooldown Filter
        if (target_detected && g_alert_queue) {
            uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            int res_idx = (int)metrics.result;
            if (res_idx >= 0 && res_idx < 6) {
                if ((now_ms - s_last_alert_time[res_idx]) >= ALERT_COOLDOWN_MS) {
                    s_last_alert_time[res_idx] = now_ms;

                    // Allocate dedicated PSRAM buffer for snapshot upload
                    uint8_t* alert_jpg = (uint8_t*)heap_caps_malloc(frame_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (alert_jpg) {
                        memcpy(alert_jpg, g_infer_staging_buf, frame_len);

                        AlertPayload alert_item;
                        strncpy(alert_item.device_id, DEVICE_ID, sizeof(alert_item.device_id) - 1);
                        alert_item.device_id[sizeof(alert_item.device_id) - 1] = '\0';

                        const char* lbl = "DETECTION";
                        float conf = 0.5f;
                        if (metrics.result == DETECTION_HUMAN) { lbl = "HUMAN"; conf = metrics.human_confidence; }
                        else if (metrics.result == DETECTION_DOG) { lbl = "DOG"; conf = metrics.dog_confidence; }
                        else if (metrics.result == DETECTION_TIGER) { lbl = "TIGER"; conf = metrics.tiger_confidence; }
                        else if (metrics.result == DETECTION_BEAR) { lbl = "BEAR"; conf = metrics.bear_confidence; }
                        else if (metrics.result == DETECTION_MULTI) { lbl = "MULTI"; conf = 0.90f; }

                        strncpy(alert_item.label, lbl, sizeof(alert_item.label) - 1);
                        alert_item.label[sizeof(alert_item.label) - 1] = '\0';
                        alert_item.confidence = conf;
                        strncpy(alert_item.vision_mode, (ACTIVE_VISION_MODE == MODE_DAY_VISION) ? "DAY" : "NIGHT", sizeof(alert_item.vision_mode) - 1);
                        alert_item.vision_mode[sizeof(alert_item.vision_mode) - 1] = '\0';
                        alert_item.timestamp_ms = now_ms;
                        alert_item.jpeg_buf = alert_jpg;
                        alert_item.jpeg_len = frame_len;

                        if (xQueueSend(g_alert_queue, &alert_item, 0) != pdTRUE) {
                            ESP_LOGW(TAG, "Alert queue full (capacity %d). Dropping frame to prevent lag.", ALERT_QUEUE_SIZE);
                            heap_caps_free(alert_jpg);
                        } else {
                            ESP_LOGI(TAG, "Queued alert for %s (%.1f%%) for asynchronous cloud upload.", lbl, conf * 100.0f);
                        }
                    }
                }
            }
        }
    }
}

// ==============================================================================
// APPLICATION ENTRY POINT
// ==============================================================================
extern "C" void app_main(void) {
    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "ESP32-S3 Standalone Edge-AI Vision Guard");
    ESP_LOGI(TAG, "Mode: %s | Dual-Core 240MHz | 16MB Flash | 8MB PSRAM",
             (ACTIVE_VISION_MODE == MODE_DAY_VISION) ? "DAY-VISION (RGB)" : "NIGHT-VISION (NoIR)");
    ESP_LOGI(TAG, "Target Backend: %s", BACKEND_SERVER_URL);
    ESP_LOGI(TAG, "==================================================");

    // Initialize NVS (required for Wi-Fi storage)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize LED GPIO
    gpio_reset_pin((gpio_num_t)LED_PIN);
    gpio_set_direction((gpio_num_t)LED_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)LED_PIN, 0);

#if defined(ALARM_BUZZER_PIN) && (ALARM_BUZZER_PIN >= 0)
    gpio_reset_pin((gpio_num_t)ALARM_BUZZER_PIN);
    gpio_set_direction((gpio_num_t)ALARM_BUZZER_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)ALARM_BUZZER_PIN, 0);
#endif

    // Allocate inter-core buffers in PSRAM
    g_snapshot_buf_size  = CAM_WIDTH * CAM_HEIGHT * 2;
    g_snapshot_psram_buf = (uint8_t*)heap_caps_malloc(g_snapshot_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_infer_staging_buf  = (uint8_t*)heap_caps_malloc(g_snapshot_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!g_snapshot_psram_buf || !g_infer_staging_buf) {
        ESP_LOGE(TAG, "Failed to allocate snapshot buffers in PSRAM!");
        return;
    }

    g_snapshot_mutex = xSemaphoreCreateMutex();

    // Create Decoupled FreeRTOS Alert Queue
    g_alert_queue = xQueueCreate(ALERT_QUEUE_SIZE, sizeof(AlertPayload));
    if (!g_alert_queue) {
        ESP_LOGE(TAG, "Failed to create FreeRTOS Alert Queue!");
    }

    if (init_camera() != ESP_OK) {
        ESP_LOGE(TAG, "Camera initialization failed! Halting.");
        return;
    }

    if (!g_inference_engine.Init(ACTIVE_VISION_MODE)) {
        ESP_LOGE(TAG, "Inference Engine initialization failed! Halting.");
        return;
    }

#if ENABLE_WIFI
    init_wifi();
    xTaskCreatePinnedToCore(alert_uploader_task, "alert_uploader", ALERT_TASK_STACK_SIZE, NULL, ALERT_TASK_PRIO, NULL, 0);
#endif

    xTaskCreatePinnedToCore(camera_stream_task, "cam_stream_task", STREAM_TASK_STACK_SIZE, NULL, CAMERA_TASK_PRIO, NULL, 0);
    xTaskCreatePinnedToCore(inference_worker_task, "inference_task", INFERENCE_TASK_STACK_SIZE, NULL, INFERENCE_TASK_PRIO, NULL, 1);

    ESP_LOGI(TAG, "All worker tasks spawned successfully.");
}

