#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include "esp_camera.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "camera_pins.h"
#include "app_config.h"
#include "image_preprocessor.h"
#include <Chirale_TensorFlowLite.h>
#include "inference_engine.h"

// Helper for dual output (simultaneously prints to Native USB CDC and Hardware UART)
#define DUAL_PRINT(x)    do { Serial.print(x); Serial0.print(x); } while(0)
#define DUAL_PRINTLN(x)  do { Serial.println(x); Serial0.println(x); } while(0)
#define DUAL_PRINTF(...) do { Serial.printf(__VA_ARGS__); Serial0.printf(__VA_ARGS__); } while(0)

// ==============================================================================
// SYNCHRONIZATION & INTER-CORE BUFFERS
// ==============================================================================
static camera_fb_t g_snapshot_fb_meta;
static uint8_t* g_snapshot_psram_buf = nullptr;
static size_t g_snapshot_buf_size = 0;

static uint8_t* g_latest_jpg_buf = nullptr;
static volatile size_t g_latest_jpg_len = 0;
// 192KB buffer in Octal PSRAM for crystal-clear VGA/SVGA/HD frames without truncation
static const size_t MAX_JPG_BUF_SIZE = 192 * 1024; 

// Dedicated staging buffer for HTTP snapshot transfers to prevent locking camera during Wi-Fi transmission
static uint8_t* g_http_jpg_buf = nullptr;

// Dedicated staging buffer for AI inference to decouple from camera DMA
static uint8_t* g_infer_staging_buf = nullptr;
static camera_fb_t g_infer_fb_meta;

// Dedicated staging buffer for Web/Video uploads (Zero memory collision with camera!)
static uint8_t* g_upload_staging_buf = nullptr;
static volatile int g_active_video_source = 0; // 0 = ESP32 Cam, 1 = Browser Webcam, 2 = Video Upload

// External Night-Vision ESP32-CAM state & staging buffer
static bool g_local_cam_ok = false;
static uint8_t* g_night_cam_rx_buf = nullptr;
static String g_night_cam_ip = NIGHT_CAM_IP;
static volatile bool g_night_cam_connected = false;

static SemaphoreHandle_t g_snapshot_mutex = nullptr;
static QueueHandle_t g_alert_queue = nullptr;
static uint32_t s_last_alert_time[6] = {0, 0, 0, 0, 0, 0};

// Shared telemetry metrics for Web Dashboard & Serial
static volatile float g_latest_human_conf = 0.0f;
static volatile float g_latest_dog_conf   = 0.0f;
static volatile float g_latest_tiger_conf = 0.0f;
static volatile float g_latest_bear_conf  = 0.0f;

static volatile uint32_t g_latest_preproc_ms = 0;
static volatile uint32_t g_latest_infer_ms   = 0;
static volatile uint32_t g_latest_total_ms   = 0;
static volatile int g_latest_result = DETECTION_NONE;
static volatile float g_confidence_threshold_user = 0.40f;
static volatile int g_active_vision_mode = ACTIVE_VISION_MODE; // 0 = DAY, 1 = NIGHT

// Remote Camera Switching Mode State (Manual / LDR / Time-Based synced from Server & Android App)
static String g_switch_mode = "manual"; // "manual" | "ldr" | "schedule"
static String g_manual_vision = "day";
static String g_night_start_hhmm = "18:30";
static String g_night_end_hhmm = "06:00";
static bool g_ldr_dark_high = true;
static int g_ldr_samples = 50;
static int g_ldr_threshold = 2000;
static String g_server_time_hhmm = "";
static int g_remote_cfg_version = -1;
static String g_backend_host = "";
static uint16_t g_backend_port = 5000;
static String g_backend_alerts_path = "/api/v1/alerts";
static bool g_backend_is_https = false;
static String g_wifi_ssid = WIFI_SSID;
static String g_wifi_pass = WIFI_PASSWORD;
static Preferences g_wifi_prefs;

static void applyNewWifiCredentials(const String& newSsid, const String& newPass) {
    String cleanSsid = newSsid;
    cleanSsid.trim();
    if (cleanSsid.length() == 0) return;

    g_wifi_ssid = cleanSsid;
    g_wifi_pass = newPass;

    g_wifi_prefs.begin("vg_wifi", false);
    g_wifi_prefs.putString("ssid", g_wifi_ssid);
    g_wifi_prefs.putString("pass", g_wifi_pass);
    g_wifi_prefs.end();

    DUAL_PRINTF("[WIFI] Saved new Wi-Fi '%s' to NVS! Reconnecting...\n", g_wifi_ssid.c_str());
    WiFi.disconnect(false);
    delay(200);
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(g_wifi_ssid.c_str(), g_wifi_pass.c_str());
    WiFi.softAP(AP_SSID, AP_PASSWORD);
}

// ==============================================================================
// ON-DEMAND 5-SECOND ENVIRONMENTAL SCAN SYSTEM
// ==============================================================================
static volatile bool g_scan_active = false;
static volatile uint32_t g_scan_start_millis = 0;
static volatile uint32_t g_scan_duration_ms = 5000;
static volatile float g_scan_peak_human_conf = 0.0f;
static volatile float g_scan_peak_dog_conf   = 0.0f;
static volatile float g_scan_peak_tiger_conf = 0.0f;
static volatile float g_scan_peak_bear_conf  = 0.0f;
static volatile int g_scan_hits_human = 0;
static volatile int g_scan_hits_dog   = 0;
static volatile int g_scan_hits_tiger = 0;
static volatile int g_scan_hits_bear  = 0;
static volatile int g_scan_final_result = DETECTION_NONE;
static volatile bool g_scan_completed = false;
static volatile bool g_continuous_mode = false; // Default: On-demand 5s scan (Press 'R' or button)
static volatile bool g_scan_alert_sent = false;  // Ensures at most 1 alert is pushed per scan session

static void triggerScan(uint32_t duration_ms = 5000) {
    g_scan_active = true;
    g_scan_start_millis = millis();
    g_scan_duration_ms = duration_ms;
    g_scan_peak_human_conf = 0.0f;
    g_scan_peak_dog_conf   = 0.0f;
    g_scan_peak_tiger_conf = 0.0f;
    g_scan_peak_bear_conf  = 0.0f;
    g_scan_hits_human = 0;
    g_scan_hits_dog   = 0;
    g_scan_hits_tiger = 0;
    g_scan_hits_bear  = 0;
    g_scan_completed = false;
    g_scan_final_result = DETECTION_NONE;
    g_scan_alert_sent = false;
    DUAL_PRINTLN("[SCAN] >>> 5-Second Environment Scan Started! (Alert Armed) <<<");
}

static InferenceEngine g_inference_engine;
static WebServer server(80);
static SemaphoreHandle_t g_inference_mutex = NULL;
static void apply_camera_vision_mode(int mode);

// ==============================================================================
// EMBEDDED WEB DASHBOARD HTML/CSS/JS (Stored in Flash PROGMEM, 0 RAM usage)
// ==============================================================================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>ESP32-S3 Edge-AI | Ultra-Clear Vision Guard</title>
  <style>
    :root {
      --bg: #070b12;
      --card-bg: rgba(15, 23, 42, 0.85);
      --card-border: rgba(255, 255, 255, 0.09);
      --text-main: #f8fafc;
      --text-sub: #94a3b8;
      --accent-cyan: #06b6d4;
      --accent-human: #10b981;
      --accent-dog: #f59e0b;
      --accent-tiger: #ff6b00;
      --accent-bear: #6366f1;
      --accent-multi: #ec4899;
      --accent-none: #475569;
    }
    * { box-sizing: border-box; margin: 0; padding: 0; }
    body {
      font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "Helvetica Neue", Arial, sans-serif;
      background: radial-gradient(ellipse at 50% 0%, #1e1b4b 0%, #070b12 70%);
      color: var(--text-main);
      min-height: 100vh;
      padding: 16px 12px;
      display: flex;
      flex-direction: column;
      align-items: center;
    }
    .container { width: 100%; max-width: 980px; display: flex; flex-direction: column; gap: 14px; }
    
    header {
      display: flex;
      justify-content: space-between;
      align-items: center;
      padding: 12px 18px;
      background: var(--card-bg);
      border: 1px solid var(--card-border);
      border-radius: 14px;
      backdrop-filter: blur(14px);
    }
    .brand h1 { font-size: 1.15rem; font-weight: 700; letter-spacing: -0.02em; display: flex; align-items: center; gap: 8px; }
    .pulse-dot { width: 9px; height: 9px; border-radius: 50%; background: #10b981; box-shadow: 0 0 10px #10b981; animation: pulse 2s infinite; }
    @keyframes pulse { 0%, 100% { opacity: 1; transform: scale(1); } 50% { opacity: 0.4; transform: scale(0.85); } }
    .brand p { font-size: 0.74rem; color: var(--text-sub); margin-top: 2px; }
    .chip-badge { font-size: 0.72rem; font-weight: 600; color: #38bdf8; background: rgba(56, 189, 248, 0.1); padding: 4px 10px; border-radius: 999px; border: 1px solid rgba(56, 189, 248, 0.25); font-family: monospace; }
    
    .grid { display: grid; grid-template-columns: 1fr; gap: 14px; }
    @media (min-width: 840px) { .grid { grid-template-columns: 1.25fr 0.95fr; } }
    
    .card {
      background: var(--card-bg);
      border: 1px solid var(--card-border);
      border-radius: 14px;
      padding: 16px;
      backdrop-filter: blur(14px);
      box-shadow: 0 8px 30px rgba(0, 0, 0, 0.35);
      position: relative;
    }

    /* Video Source Navigation Tabs */
    .source-nav {
      display: flex;
      gap: 6px;
      margin-bottom: 12px;
      background: rgba(0, 0, 0, 0.35);
      padding: 5px;
      border-radius: 10px;
      border: 1px solid rgba(255, 255, 255, 0.08);
    }
    .src-btn {
      flex: 1;
      background: transparent;
      border: 1px solid transparent;
      color: var(--text-sub);
      padding: 8px 10px;
      border-radius: 8px;
      font-size: 0.76rem;
      font-weight: 600;
      cursor: pointer;
      display: flex;
      align-items: center;
      justify-content: center;
      gap: 6px;
      transition: all 0.25s ease;
    }
    .src-btn:hover {
      color: #fff;
      background: rgba(255, 255, 255, 0.05);
    }
    .src-btn.active {
      color: #fff;
      background: linear-gradient(135deg, rgba(6, 182, 212, 0.25), rgba(16, 185, 129, 0.25));
      border: 1px solid rgba(6, 182, 212, 0.45);
      box-shadow: 0 0 14px rgba(6, 182, 212, 0.3);
    }
    
    .video-viewport {
      position: relative;
      width: 100%;
      border-radius: 12px;
      overflow: hidden;
      background: #000;
      border: 1px solid rgba(255, 255, 255, 0.14);
      aspect-ratio: 4 / 3;
      display: flex;
      align-items: center;
      justify-content: center;
      box-shadow: 0 10px 35px rgba(0, 0, 0, 0.5);
    }
    .video-viewport img, .video-viewport video {
      width: 100%;
      height: 100%;
      object-fit: contain;
      display: block;
      image-rendering: -webkit-optimize-contrast;
      image-rendering: crisp-edges;
      filter: contrast(1.12) brightness(1.10) saturate(1.35);
      transition: filter 0.2s ease;
    }
    .hud-canvas {
      position: absolute;
      top: 0;
      left: 0;
      width: 100%;
      height: 100%;
      pointer-events: none;
    }
    .hud-top-left {
      position: absolute;
      top: 10px;
      left: 10px;
      background: rgba(0, 0, 0, 0.75);
      backdrop-filter: blur(6px);
      padding: 4px 9px;
      border-radius: 6px;
      font-size: 0.72rem;
      font-family: monospace;
      color: #38bdf8;
      border: 1px solid rgba(56, 189, 248, 0.3);
      display: flex;
      align-items: center;
      gap: 6px;
      z-index: 5;
    }
    .hud-top-right {
      position: absolute;
      top: 10px;
      right: 10px;
      padding: 4px 10px;
      border-radius: 6px;
      font-size: 0.74rem;
      font-weight: 700;
      letter-spacing: 0.04em;
      transition: all 0.3s;
      z-index: 5;
    }

    /* Video Upload Dropzone and Player Controls */
    .video-upload-panel {
      margin-top: 10px;
      display: flex;
      flex-direction: column;
      gap: 8px;
    }
    .drop-zone {
      border: 2px dashed rgba(56, 189, 248, 0.4);
      background: rgba(15, 23, 42, 0.6);
      border-radius: 10px;
      padding: 14px 16px;
      text-align: center;
      cursor: pointer;
      transition: all 0.25s ease;
      display: flex;
      flex-direction: column;
      align-items: center;
      gap: 4px;
    }
    .drop-zone:hover, .drop-zone.dragover {
      border-color: #38bdf8;
      background: rgba(56, 189, 248, 0.12);
      box-shadow: 0 0 20px rgba(56, 189, 248, 0.2);
    }
    .drop-icon { font-size: 1.5rem; }
    .drop-text { font-size: 0.78rem; color: #f1f5f9; }
    .drop-text strong { color: #38bdf8; }
    .drop-sub { font-size: 0.68rem; color: var(--text-sub); }
    
    .video-controls-row {
      display: flex;
      align-items: center;
      gap: 8px;
      background: rgba(0, 0, 0, 0.35);
      padding: 8px 12px;
      border-radius: 8px;
      border: 1px solid rgba(255, 255, 255, 0.06);
      flex-wrap: wrap;
    }
    .video-scrubber {
      flex: 1;
      accent-color: var(--accent-cyan);
      cursor: pointer;
      min-width: 100px;
    }
    .time-display {
      font-family: monospace;
      font-size: 0.72rem;
      color: #38bdf8;
      white-space: nowrap;
    }
    .btn-sm {
      padding: 4px 8px !important;
      font-size: 0.72rem !important;
    }

    /* Webcam Control Panel */
    .webcam-ctrl-panel {
      margin-top: 10px;
      background: rgba(0, 0, 0, 0.3);
      border: 1px solid rgba(56, 189, 248, 0.25);
      border-radius: 9px;
      padding: 8px 12px;
    }
    .webcam-status-row {
      display: flex;
      justify-content: space-between;
      align-items: center;
      flex-wrap: wrap;
      gap: 8px;
    }

    /* Radar scanline laser effect when 5s scan is active */
    .scan-laser {
      position: absolute;
      left: 0;
      right: 0;
      height: 3px;
      background: linear-gradient(90deg, transparent, #10b981, #38bdf8, #10b981, transparent);
      box-shadow: 0 0 14px #10b981, 0 0 24px #38bdf8;
      pointer-events: none;
      display: none;
      z-index: 10;
    }
    @keyframes laserSweep {
      0% { top: 0%; opacity: 0.9; }
      50% { top: 100%; opacity: 1; }
      100% { top: 0%; opacity: 0.9; }
    }
    .scanning-active .scan-laser {
      display: block;
      animation: laserSweep 1.8s ease-in-out infinite;
    }
    
    /* Prominent 5-Second Scan Button */
    .scan-action-box {
      margin-top: 12px;
      display: flex;
      flex-direction: column;
      gap: 8px;
    }
    .btn-scan {
      background: linear-gradient(135deg, #059669 0%, #10b981 100%);
      color: #fff;
      border: 1px solid rgba(16, 185, 129, 0.6);
      padding: 12px 18px;
      border-radius: 10px;
      font-size: 0.96rem;
      font-weight: 700;
      letter-spacing: 0.02em;
      cursor: pointer;
      display: flex;
      align-items: center;
      justify-content: center;
      gap: 10px;
      box-shadow: 0 4px 20px rgba(16, 185, 129, 0.4);
      transition: all 0.25s ease;
    }
    .btn-scan:hover {
      transform: translateY(-2px);
      box-shadow: 0 6px 26px rgba(16, 185, 129, 0.6);
      filter: brightness(1.1);
    }
    .btn-scan:active {
      transform: translateY(0);
    }
    .btn-scan.scanning {
      background: linear-gradient(135deg, #d97706 0%, #f59e0b 100%);
      border-color: #f59e0b;
      box-shadow: 0 4px 20px rgba(245, 158, 11, 0.5);
      animation: pulseScan 1.2s infinite;
    }
    @keyframes pulseScan {
      0%, 100% { transform: scale(1); }
      50% { transform: scale(1.02); }
    }
    .kbd-hint {
      background: rgba(0, 0, 0, 0.35);
      border: 1px solid rgba(255, 255, 255, 0.25);
      border-radius: 5px;
      padding: 2px 7px;
      font-size: 0.72rem;
      font-family: monospace;
      font-weight: 700;
      color: #f8fafc;
    }
    
    /* 5s Countdown Progress Bar */
    .scan-prog-wrap {
      width: 100%;
      height: 7px;
      background: rgba(255, 255, 255, 0.08);
      border-radius: 4px;
      overflow: hidden;
      display: none;
    }
    .scan-prog-fill {
      height: 100%;
      width: 0%;
      background: linear-gradient(90deg, #10b981, #06b6d4);
      transition: width 0.1s linear;
      box-shadow: 0 0 10px #10b981;
    }

    .controls-row {
      display: flex;
      gap: 8px;
      margin-top: 10px;
      flex-wrap: wrap;
    }
    .btn {
      background: rgba(255, 255, 255, 0.06);
      border: 1px solid rgba(255, 255, 255, 0.12);
      color: var(--text-main);
      padding: 6px 12px;
      border-radius: 8px;
      font-size: 0.76rem;
      font-weight: 500;
      cursor: pointer;
      display: inline-flex;
      align-items: center;
      gap: 6px;
      transition: all 0.2s ease;
    }
    .btn:hover { background: rgba(255, 255, 255, 0.12); border-color: rgba(255, 255, 255, 0.25); }
    .btn.active { background: rgba(16, 185, 129, 0.2); border-color: #10b981; color: #34d399; }
    .btn-vision-day {
      background: linear-gradient(135deg, #d97706 0%, #b45309 100%) !important;
      border-color: #f59e0b !important;
      color: #fff !important;
      box-shadow: 0 0 12px rgba(245, 158, 11, 0.4) !important;
      font-weight: 700 !important;
    }
    .btn-vision-night {
      background: linear-gradient(135deg, #4f46e5 0%, #3730a3 100%) !important;
      border-color: #818cf8 !important;
      color: #fff !important;
      box-shadow: 0 0 12px rgba(99, 102, 241, 0.5) !important;
      font-weight: 700 !important;
    }
    .btn-record {
      background: rgba(239, 68, 68, 0.15) !important;
      border-color: #ef4444 !important;
      color: #fca5a5 !important;
      font-weight: 600 !important;
    }
    .btn-record:hover {
      background: rgba(239, 68, 68, 0.3) !important;
      border-color: #f87171 !important;
    }
    .btn-record.recording {
      background: #dc2626 !important;
      color: #ffffff !important;
      border-color: #f87171 !important;
      box-shadow: 0 0 16px rgba(239, 68, 68, 0.8) !important;
      animation: recPulse 1s infinite;
    }
    @keyframes recPulse {
      0%, 100% { opacity: 1; transform: scale(1); }
      50% { opacity: 0.75; transform: scale(1.02); }
    }
    
    .status-banner {
      margin-top: 10px;
      padding: 12px;
      text-align: center;
      border-radius: 10px;
      font-weight: 700;
      font-size: 0.92rem;
      letter-spacing: 0.04em;
      transition: all 0.3s ease;
    }
    .status-NONE       { background: rgba(71, 85, 105, 0.2); color: #94a3b8; border: 1px solid var(--accent-none); }
    .status-SCANNING   { background: rgba(6, 182, 212, 0.2); color: #38bdf8; border: 1px solid var(--accent-cyan); box-shadow: 0 0 20px rgba(6, 182, 212, 0.3); }
    .status-HUMAN      { background: rgba(16, 185, 129, 0.2); color: #34d399; border: 1px solid var(--accent-human); box-shadow: 0 0 20px rgba(16, 185, 129, 0.35); }
    .status-CLEAR      { background: rgba(56, 189, 248, 0.15); color: #7dd3fc; border: 1px solid rgba(56, 189, 248, 0.4); }
    .status-DOG        { background: rgba(245, 158, 11, 0.2); color: #fbbf24; border: 1px solid var(--accent-dog); box-shadow: 0 0 18px rgba(245, 158, 11, 0.25); }
    .status-TIGER      { background: rgba(255, 107, 0, 0.2); color: #ff8533; border: 1px solid var(--accent-tiger); box-shadow: 0 0 22px rgba(255, 107, 0, 0.35); }
    .status-BEAR       { background: rgba(99, 102, 241, 0.2); color: #818cf8; border: 1px solid var(--accent-bear); box-shadow: 0 0 20px rgba(99, 102, 241, 0.3); }
    .status-MULTI      { background: rgba(236, 72, 153, 0.2); color: #f472b6; border: 1px solid var(--accent-multi); box-shadow: 0 0 22px rgba(236, 72, 153, 0.35); }

    .meter-grid { display: flex; flex-direction: column; gap: 10px; }
    .meter-box {
      background: rgba(0, 0, 0, 0.3);
      border: 1px solid rgba(255, 255, 255, 0.06);
      border-radius: 9px;
      padding: 10px 12px;
    }
    .meter-box-primary {
      border: 1px solid rgba(16, 185, 129, 0.3);
      background: rgba(16, 185, 129, 0.05);
    }
    .meter-header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 5px; }
    .meter-title { font-size: 0.82rem; font-weight: 600; display: flex; align-items: center; gap: 6px; }
    .meter-val { font-size: 1.15rem; font-weight: 700; font-family: monospace; }
    .meter-track {
      position: relative;
      height: 12px;
      background: rgba(255, 255, 255, 0.06);
      border-radius: 6px;
      overflow: hidden;
    }
    .meter-fill { height: 100%; border-radius: 6px; transition: width 0.25s ease; width: 0%; }
    .fill-human { background: linear-gradient(90deg, #059669, #10b981); box-shadow: 0 0 10px #10b981; }
    .fill-dog   { background: linear-gradient(90deg, #d97706, #f59e0b); }
    .fill-tiger { background: linear-gradient(90deg, #ea580c, #ff6b00); }
    .fill-bear  { background: linear-gradient(90deg, #4338ca, #6366f1); }
    
    .kpi-grid { display: grid; grid-template-columns: repeat(2, 1fr); gap: 8px; margin-top: 10px; }
    .kpi-card {
      background: rgba(0, 0, 0, 0.25);
      border: 1px solid rgba(255, 255, 255, 0.05);
      border-radius: 8px;
      padding: 9px;
    }
    .kpi-label { font-size: 0.70rem; color: var(--text-sub); }
    .kpi-val { font-size: 0.95rem; font-weight: 700; font-family: monospace; color: #38bdf8; margin-top: 2px; }
    
    .slider-row {
      display: flex;
      align-items: center;
      gap: 10px;
      margin-top: 8px;
      background: rgba(0, 0, 0, 0.25);
      padding: 7px 12px;
      border-radius: 8px;
      border: 1px solid rgba(255, 255, 255, 0.05);
    }
    .slider-row label { font-size: 0.74rem; color: var(--text-sub); white-space: nowrap; }
    .slider-row input[type=range] { flex: 1; accent-color: var(--accent-cyan); }
    .slider-val { font-family: monospace; font-size: 0.82rem; font-weight: 700; color: #38bdf8; min-width: 38px; }

    .res-select {
      background: rgba(15, 23, 42, 0.9);
      border: 1px solid rgba(56, 189, 248, 0.3);
      color: #38bdf8;
      border-radius: 6px;
      padding: 5px 8px;
      font-size: 0.76rem;
      font-weight: 600;
      outline: none;
      cursor: pointer;
    }
    .res-select option {
      background: #0f172a;
      color: #f8fafc;
    }

    .color-panel {
      margin-top: 10px;
      background: rgba(0, 0, 0, 0.2);
      border: 1px solid rgba(255, 255, 255, 0.06);
      border-radius: 9px;
      padding: 10px;
    }
    .color-panel-header {
      font-size: 0.74rem;
      font-weight: 600;
      color: #38bdf8;
      display: flex;
      justify-content: space-between;
      align-items: center;
      margin-bottom: 6px;
    }
    .color-presets {
      display: flex;
      gap: 6px;
      margin-top: 6px;
      flex-wrap: wrap;
    }
    .preset-btn {
      font-size: 0.68rem;
      padding: 3px 8px;
      background: rgba(255, 255, 255, 0.07);
      border: 1px solid rgba(255, 255, 255, 0.12);
      border-radius: 6px;
      color: #f1f5f9;
      cursor: pointer;
    }
    .preset-btn:hover { background: rgba(56, 189, 248, 0.2); border-color: #38bdf8; }

    .timeline-box {
      margin-top: 10px;
      background: rgba(0, 0, 0, 0.3);
      border: 1px solid rgba(255, 255, 255, 0.05);
      border-radius: 9px;
      padding: 9px;
      max-height: 120px;
      overflow-y: auto;
    }
    .timeline-title { font-size: 0.76rem; font-weight: 600; color: var(--text-sub); margin-bottom: 5px; display: flex; justify-content: space-between; }
    .timeline-item {
      font-size: 0.72rem;
      font-family: monospace;
      padding: 3px 0;
      border-bottom: 1px solid rgba(255, 255, 255, 0.04);
      display: flex;
      justify-content: space-between;
      align-items: center;
    }
    .badge-tag { padding: 1px 6px; border-radius: 4px; font-size: 0.68rem; font-weight: 600; }
    .tag-HUMAN { background: rgba(16, 185, 129, 0.2); color: #34d399; }
    .tag-DOG   { background: rgba(245, 158, 11, 0.2); color: #fbbf24; }
    .tag-TIGER { background: rgba(255, 107, 0, 0.2); color: #ff8533; }
    .tag-BEAR  { background: rgba(99, 102, 241, 0.2); color: #818cf8; }
    .tag-NONE  { background: rgba(71, 85, 105, 0.2); color: #94a3b8; }
    .tag-CLEAR { background: rgba(56, 189, 248, 0.2); color: #38bdf8; }
  </style>
</head>
<body>
  <div class="container">
    <header>
      <div class="brand">
        <h1><span class="pulse-dot"></span> ESP32-S3 Ultra-Clear Vision Guard</h1>
        <p>VWW MobileNet INT8 &bull; Precision Edge Classifier</p>
      </div>
      <div class="chip-badge">Xtensa LX7 Vector DSP &bull; INT8</div>
    </header>

    <div class="grid">
      <!-- Left Column: Video & Controls -->
      <div class="card">
        <!-- Input Video Source Selector Tabs -->
        <div class="source-nav">
          <button id="srcBtnEsp" class="src-btn active" onclick="switchVideoSource('esp')">
            <span>📹</span> ESP32 Camera
          </button>
          <button id="srcBtnWebcam" class="src-btn" onclick="switchVideoSource('webcam')">
            <span>💻</span> Browser Webcam
          </button>
          <button id="srcBtnVideo" class="src-btn" onclick="switchVideoSource('video')">
            <span>📁</span> Upload Video File
          </button>
        </div>

        <div class="video-viewport" id="videoViewport">
          <img id="streamImg" src="/snapshot" alt="Live Camera Stream" />
          <video id="activeVideo" playsinline muted autoplay style="display: none;"></video>
          <canvas id="inferCanvas" width="640" height="480" style="display: none;"></canvas>
          <div class="scan-laser"></div>
          <canvas id="hudCanvas" class="hud-canvas"></canvas>
          <div class="hud-top-left">
            <span id="liveDot">🔴 LIVE</span>
            <span id="fpsVal">-- FPS</span>
            <span id="sourceTag" style="color: #34d399; font-weight: 700;">ESP-CAM</span>
          </div>
          <div id="hudBadge" class="hud-top-right status-NONE">READY [PRESS 'R']</div>
        </div>

        <!-- Video Upload Dropzone and Player Controls -->
        <div id="videoUploadBox" class="video-upload-panel" style="display: none;">
          <div class="drop-zone" id="dropZone" onclick="document.getElementById('videoFileInput').click()">
            <input type="file" id="videoFileInput" accept="video/mp4,video/webm,video/ogg,video/quicktime,video/avi" style="display:none;" onchange="onVideoFileSelected(this.files[0])">
            <div class="drop-icon">🎬</div>
            <div class="drop-text" id="dropText"><strong>Click to select video</strong> or Drag & Drop file here (.mp4, .webm, .mov)</div>
            <div class="drop-sub">Streams frames directly to ESP32-S3 for real-time edge neural inference</div>
          </div>
          <div id="videoControlsRow" class="video-controls-row" style="display: none;">
            <button id="btnVideoPlayPause" class="btn btn-sm" onclick="toggleVideoPlay()">▶ Play</button>
            <button class="btn btn-sm" onclick="stepVideoFrame(1)">>| Frame</button>
            <input type="range" id="videoScrubber" min="0" max="100" value="0" step="0.1" oninput="onVideoScrub(this.value)" class="video-scrubber">
            <span id="videoTimeDisplay" class="time-display">00:00 / 00:00</span>
            <select id="videoSpeedSelect" class="res-select btn-sm" onchange="onVideoSpeedChange(this.value)">
              <option value="0.5">0.5x</option>
              <option value="1" selected>1.0x</option>
              <option value="1.5">1.5x</option>
              <option value="2">2.0x</option>
            </select>
            <button id="btnVideoLoop" class="btn btn-sm active" onclick="toggleVideoLoop()">🔁 Loop</button>
          </div>
        </div>

        <!-- Webcam Device Selector and Status Controls -->
        <div id="webcamControlBox" class="webcam-ctrl-panel" style="display: none;">
          <div class="webcam-status-row">
            <span id="webcamStatusText" style="color: #38bdf8; font-size: 0.76rem;">📷 Browser Webcam Streaming to ESP32</span>
            <div style="display: flex; gap: 6px; align-items: center;">
              <select id="webcamDeviceSelect" class="res-select" style="max-width: 170px;" onchange="onWebcamDeviceSelected(this.value)"></select>
              <button id="btnWebcamPause" class="btn btn-sm" onclick="toggleWebcamStreaming()">⏸ Pause Feed</button>
            </div>
          </div>
        </div>

        <!-- 5-Second Scan Action Bar -->
        <div class="scan-action-box">
          <button id="btnScan" class="btn-scan" onclick="triggerScan()">
            <span class="scan-pulse">⚡</span>
            <span id="scanBtnText">Scan Environment (5s)</span>
            <kbd class="kbd-hint">Press 'R'</kbd>
          </button>
          
          <div id="scanProgWrap" class="scan-prog-wrap">
            <div id="scanProgFill" class="scan-prog-fill"></div>
          </div>
        </div>

        <div id="statusBanner" class="status-banner status-NONE">
          READY: CLICK SCAN OR PRESS 'R' TO SCAN ENVIRONMENT FOR 5 SECONDS
        </div>

        <div class="controls-row">
          <button id="btnVisionMode" class="btn btn-vision-day" onclick="toggleVisionMode()">☀️ DAY-VISION (RGB)</button>
          <button id="btnMode" class="btn" onclick="toggleMode()">⏱️ Mode: 5s On-Demand</button>
          <button id="btnPlayPause" class="btn" onclick="toggleStream()">⏸ Pause Feed</button>
          <button id="btnSound" class="btn" onclick="toggleSound()">🔔 Alert Sound: OFF</button>
          <button class="btn" onclick="captureSnapshot()">📷 Snapshot</button>
          <button id="btnRecordVideo" class="btn btn-record" onclick="toggleVideoRecording()">🎥 Record IR Video</button>
          <button class="btn" onclick="toggleVFlip()">🔄 Flip V</button>
          <button class="btn" onclick="toggleHMirror()">🪞 Mirror H</button>
          <button class="btn" onclick="toggleFullscreen()">⛶ Fullscreen</button>
        </div>

        <!-- Camera Resolution, Clarity & Color Panel (ESP32 Camera specific) -->
        <div class="color-panel" id="camDspPanel">
          <div class="color-panel-header">
            <span>🔍 Resolution, Clarity & Sharpness Controls</span>
            <span style="font-size: 0.68rem; color: #34d399;">Active DSP Tuning</span>
          </div>

          <div class="slider-row">
            <label>Night ESP-CAM IP:</label>
            <div style="display: flex; gap: 6px; flex: 1;">
              <input type="text" id="nightCamIpInput" value="" placeholder="192.168.4.2" style="flex: 1; padding: 5px 8px; border-radius: 6px; border: 1px solid rgba(255,255,255,0.18); background: rgba(15,23,42,0.85); color: #e2e8f0; font-size: 0.78rem;">
              <button class="btn btn-sm" onclick="saveNightCamIp()">Save IP</button>
            </div>
            <span id="nightCamStatus" class="slider-val">External IR</span>
          </div>

          <div class="slider-row">
            <label>Camera Resolution:</label>
            <select id="resSelect" class="res-select" onchange="onResChange(this.value)">
              <option value="8" selected>VGA 640x480 (Crisp & High Clarity - Recommended)</option>
              <option value="9">SVGA 800x600 (High-Definition Studio)</option>
              <option value="11">HD 1280x720 (Ultra Detailed 720p)</option>
              <option value="5">QVGA 320x240 (Fast Motion 30+ FPS)</option>
            </select>
          </div>

          <div class="slider-row">
            <label>Hardware Sharpness:</label>
            <input type="range" id="sharpSlider" min="-2" max="2" value="2" oninput="onSharpChange(this.value)">
            <span id="sharpDisplay" class="slider-val">+2 (Max Crisp)</span>
          </div>

          <div class="slider-row">
            <label>Color Saturation:</label>
            <input type="range" id="satSlider" min="100" max="240" value="145" oninput="onFilterChange()">
            <span id="satDisplay" class="slider-val">145%</span>
          </div>
          <div class="slider-row">
            <label>Brightness Boost:</label>
            <input type="range" id="brightSlider" min="80" max="160" value="112" oninput="onFilterChange()">
            <span id="brightDisplay" class="slider-val">112%</span>
          </div>
          <div class="slider-row">
            <label>Crisp Contrast:</label>
            <input type="range" id="contSlider" min="80" max="160" value="115" oninput="onFilterChange()">
            <span id="contDisplay" class="slider-val">115%</span>
          </div>
          <div class="color-presets">
            <button class="preset-btn" onclick="applyClarityPreset('8', 2, 145, 112, 115)">💎 Crystal Clear (Recommended)</button>
            <button class="preset-btn" onclick="applyClarityPreset('9', 2, 160, 115, 120)">🌟 Ultra Sharp HD</button>
            <button class="preset-btn" onclick="applyClarityPreset('8', 1, 110, 135, 120)">💡 Bright Room Boost</button>
            <button class="preset-btn" onclick="applyClarityPreset('5', 0, 100, 100, 100)">⚡ Fast QVGA</button>
          </div>
        </div>

        <div class="slider-row">
          <label>Confidence Threshold:</label>
          <input type="range" id="threshSlider" min="20" max="90" value="40" oninput="onThreshChange(this.value)">
          <span id="threshDisplay" class="slider-val">40%</span>
        </div>
      </div>

      <!-- Right Column: Detection Meters & Diagnostics -->
      <div class="card">
        <div class="meter-grid">
          <!-- Human Detection (Primary Target) -->
          <div class="meter-box meter-box-primary">
            <div class="meter-header">
              <span class="meter-title">👤 Human Presence (Visual Wake Words)</span>
              <span id="humanVal" class="meter-val" style="color: #34d399;">0.0%</span>
            </div>
            <div class="meter-track">
              <div id="humanBar" class="meter-fill fill-human"></div>
            </div>
          </div>

          <!-- Dog -->
          <div class="meter-box">
            <div class="meter-header">
              <span class="meter-title">🐕 Dog (Canine Detection)</span>
              <span id="dogVal" class="meter-val" style="color: #fbbf24;">0.0%</span>
            </div>
            <div class="meter-track">
              <div id="dogBar" class="meter-fill fill-dog"></div>
            </div>
          </div>

          <!-- Tiger -->
          <div class="meter-box">
            <div class="meter-header">
              <span class="meter-title">🐅 Tiger (Predator Alert)</span>
              <span id="tigerVal" class="meter-val" style="color: #ff8533;">0.0%</span>
            </div>
            <div class="meter-track">
              <div id="tigerBar" class="meter-fill fill-tiger"></div>
            </div>
          </div>

          <!-- Bear -->
          <div class="meter-box">
            <div class="meter-header">
              <span class="meter-title">🐻 Bear (Wildlife Alert)</span>
              <span id="bearVal" class="meter-val" style="color: #818cf8;">0.0%</span>
            </div>
            <div class="meter-track">
              <div id="bearBar" class="meter-fill fill-bear"></div>
            </div>
          </div>
        </div>

        <!-- KPI Telemetry Cards -->
        <div class="kpi-grid">
          <div class="kpi-card">
            <div class="kpi-label">Pipeline Latency</div>
            <div id="kpiTotal" class="kpi-val">-- ms</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">DSP Inference</div>
            <div id="kpiInfer" class="kpi-val">-- ms</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">Image Preprocess</div>
            <div id="kpiPreproc" class="kpi-val">-- ms</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">Scan Peak Human</div>
            <div id="kpiPeak" class="kpi-val" style="color: #34d399;">-- %</div>
          </div>
        </div>

        <!-- Detection History Log -->
        <div class="timeline-box">
          <div class="timeline-title">
            <span>DETECTION EVENT LOG</span>
            <span style="font-size: 0.68rem; cursor: pointer; color: #38bdf8;" onclick="document.getElementById('timelineList').innerHTML=''">Clear</span>
          </div>
          <div id="timelineList"></div>
        </div>
      </div>
    </div>
  </div>

  <script>
    // State management
    let activeSource = 'esp'; // 'esp', 'webcam', 'video'
    let streaming = true;
    let soundEnabled = false;
    let audioCtx = null;
    let lastStatusCode = 'NONE';
    let currentStatusCode = 'NONE';
    let latestHuman = 0.0, latestDog = 0.0, latestTiger = 0.0, latestBear = 0.0;
    let smoothHuman = 0.0, smoothDog = 0.0, smoothTiger = 0.0, smoothBear = 0.0;
    let frameCount = 0, lastFpsCheck = performance.now();
    let userThreshold = 45;
    let isContinuous = false;
    let currentVisionMode = 'day';

    // Scan state tracking
    let isScanningLocal = false;
    let scanTimer = null;
    let scanStartTime = 0;
    const SCAN_DURATION_MS = 5000;
    let localScanPeakHuman = 0.0, localScanPeakDog = 0.0, localScanPeakTiger = 0.0, localScanPeakBear = 0.0;

    // DOM Elements
    const streamImg = document.getElementById('streamImg');
    const activeVideo = document.getElementById('activeVideo');
    const inferCanvas = document.getElementById('inferCanvas');
    const inferCtx = inferCanvas.getContext('2d', { willReadFrequently: true });
    const hudCanvas = document.getElementById('hudCanvas');
    const hudCtx = hudCanvas.getContext('2d');
    const videoViewport = document.getElementById('videoViewport');
    const btnScan = document.getElementById('btnScan');
    const scanBtnText = document.getElementById('scanBtnText');
    const scanProgWrap = document.getElementById('scanProgWrap');
    const scanProgFill = document.getElementById('scanProgFill');
    const sourceTag = document.getElementById('sourceTag');
    const videoUploadBox = document.getElementById('videoUploadBox');
    const webcamControlBox = document.getElementById('webcamControlBox');
    const camDspPanel = document.getElementById('camDspPanel');

    // Webcam stream state
    let webcamMediaStream = null;
    let isWebcamStreaming = false;
    let inferTimerId = null;
    let isPostingFrame = false;

    // Video player state
    let isVideoPlaying = false;
    let isVideoLoop = true;

    // Resize HUD canvas to viewport
    function syncHudCanvas() {
      const rect = videoViewport.getBoundingClientRect();
      if (rect.width > 0 && rect.height > 0) {
        hudCanvas.width = rect.width;
        hudCanvas.height = rect.height;
      }
    }
    window.addEventListener('resize', syncHudCanvas);
    syncHudCanvas();

    // =========================================================================
    // VIDEO SOURCE SWITCHER (ESP32 CAMERA / WEBCAM / UPLOAD VIDEO)
    // =========================================================================
    function switchVideoSource(source) {
      if (activeSource === source) return;
      activeSource = source;
      fetch('/control?source=' + source).catch(()=>{});

      // Update Tab Buttons
      document.getElementById('srcBtnEsp').classList.toggle('active', source === 'esp');
      document.getElementById('srcBtnWebcam').classList.toggle('active', source === 'webcam');
      document.getElementById('srcBtnVideo').classList.toggle('active', source === 'video');

      // Stop previous streams
      stopWebcam();
      pauseUploadedVideo();

      if (source === 'esp') {
        streamImg.style.display = 'block';
        activeVideo.style.display = 'none';
        videoUploadBox.style.display = 'none';
        webcamControlBox.style.display = 'none';
        camDspPanel.style.display = 'block';
        sourceTag.textContent = 'ESP-CAM';
        sourceTag.style.color = '#34d399';
        streaming = true;
        fetchNextFrame();
      } else if (source === 'webcam') {
        streaming = false; // Stop ESP frame fetch
        streamImg.style.display = 'none';
        activeVideo.style.display = 'block';
        videoUploadBox.style.display = 'none';
        webcamControlBox.style.display = 'block';
        camDspPanel.style.display = 'none';
        sourceTag.textContent = 'WEBCAM';
        sourceTag.style.color = '#38bdf8';
        startWebcam();
      } else if (source === 'video') {
        streaming = false; // Stop ESP frame fetch
        streamImg.style.display = 'none';
        activeVideo.style.display = 'block';
        videoUploadBox.style.display = 'flex';
        webcamControlBox.style.display = 'none';
        camDspPanel.style.display = 'none';
        sourceTag.textContent = 'VIDEO';
        sourceTag.style.color = '#f59e0b';
      }
      clearHud();
    }

    // =========================================================================
    // BROWSER WEBCAM ACCESS
    // =========================================================================
    async function startWebcam(deviceId = null) {
      try {
        const constraints = {
          video: deviceId ? { deviceId: { exact: deviceId } } : {
            width: { ideal: 640 },
            height: { ideal: 480 },
            facingMode: 'user'
          },
          audio: false
        };

        if (webcamMediaStream) {
          webcamMediaStream.getTracks().forEach(t => t.stop());
        }

        const stream = await navigator.mediaDevices.getUserMedia(constraints);
        webcamMediaStream = stream;
        activeVideo.srcObject = stream;
        activeVideo.play();
        isWebcamStreaming = true;

        document.getElementById('webcamStatusText').textContent = '📷 Browser Webcam Active (Sending frames to ESP32-S3)';
        document.getElementById('btnWebcamPause').textContent = '⏸ Pause Feed';

        // Enumerate devices for selector
        populateWebcamDevices();

        // Start external frame inference loop
        startFrameInferenceLoop();
      } catch (err) {
        console.error('Webcam error:', err);
        document.getElementById('webcamStatusText').textContent = '⚠️ Webcam access denied or unavailable: ' + err.message;
      }
    }

    async function populateWebcamDevices() {
      try {
        const devices = await navigator.mediaDevices.enumerateDevices();
        const videoDevices = devices.filter(d => d.kind === 'videoinput');
        const sel = document.getElementById('webcamDeviceSelect');
        sel.innerHTML = '';
        videoDevices.forEach((d, idx) => {
          const opt = document.createElement('option');
          opt.value = d.deviceId;
          opt.textContent = d.label || `Camera ${idx + 1}`;
          sel.appendChild(opt);
        });
      } catch (e) {}
    }

    function onWebcamDeviceSelected(deviceId) {
      if (deviceId) {
        startWebcam(deviceId);
      }
    }

    function toggleWebcamStreaming() {
      isWebcamStreaming = !isWebcamStreaming;
      const btn = document.getElementById('btnWebcamPause');
      if (isWebcamStreaming) {
        activeVideo.play();
        btn.textContent = '⏸ Pause Feed';
      } else {
        activeVideo.pause();
        btn.textContent = '▶ Resume Feed';
      }
    }

    function stopWebcam() {
      if (webcamMediaStream) {
        webcamMediaStream.getTracks().forEach(t => t.stop());
        webcamMediaStream = null;
      }
      isWebcamStreaming = false;
      stopFrameInferenceLoop();
    }

    // =========================================================================
    // UPLOAD VIDEO FILE OPTION
    // =========================================================================
    const dropZone = document.getElementById('dropZone');
    ['dragenter', 'dragover'].forEach(eventName => {
      dropZone.addEventListener(eventName, (e) => {
        e.preventDefault();
        dropZone.classList.add('dragover');
      }, false);
    });
    ['dragleave', 'drop'].forEach(eventName => {
      dropZone.addEventListener(eventName, (e) => {
        e.preventDefault();
        dropZone.classList.remove('dragover');
      }, false);
    });
    dropZone.addEventListener('drop', (e) => {
      const dt = e.dataTransfer;
      const files = dt.files;
      if (files.length > 0) {
        onVideoFileSelected(files[0]);
      }
    });

    function onVideoFileSelected(file) {
      if (!file) return;
      const url = URL.createObjectURL(file);
      activeVideo.srcObject = null;
      activeVideo.src = url;
      activeVideo.loop = isVideoLoop;
      activeVideo.load();

      document.getElementById('dropText').innerHTML = `<strong>Selected:</strong> ${file.name} (${(file.size / (1024*1024)).toFixed(1)} MB)`;
      document.getElementById('videoControlsRow').style.display = 'flex';

      activeVideo.onloadedmetadata = () => {
        document.getElementById('videoScrubber').max = activeVideo.duration;
        updateVideoTimeDisplay();
        activeVideo.play();
        isVideoPlaying = true;
        document.getElementById('btnVideoPlayPause').textContent = '⏸ Pause';
        startFrameInferenceLoop();
      };

      activeVideo.ontimeupdate = () => {
        document.getElementById('videoScrubber').value = activeVideo.currentTime;
        updateVideoTimeDisplay();
      };

      activeVideo.onended = () => {
        if (!isVideoLoop) {
          isVideoPlaying = false;
          document.getElementById('btnVideoPlayPause').textContent = '▶ Play';
        }
      };
    }

    function toggleVideoPlay() {
      if (!activeVideo.src) return;
      if (activeVideo.paused) {
        activeVideo.play();
        isVideoPlaying = true;
        document.getElementById('btnVideoPlayPause').textContent = '⏸ Pause';
        startFrameInferenceLoop();
      } else {
        activeVideo.pause();
        isVideoPlaying = false;
        document.getElementById('btnVideoPlayPause').textContent = '▶ Play';
      }
    }

    function pauseUploadedVideo() {
      if (activeVideo && !activeVideo.paused) {
        activeVideo.pause();
        isVideoPlaying = false;
        const btn = document.getElementById('btnVideoPlayPause');
        if (btn) btn.textContent = '▶ Play';
      }
      stopFrameInferenceLoop();
    }

    function stepVideoFrame(seconds = 0.05) {
      if (!activeVideo.src) return;
      activeVideo.pause();
      isVideoPlaying = false;
      document.getElementById('btnVideoPlayPause').textContent = '▶ Play';
      activeVideo.currentTime = Math.min(activeVideo.duration, activeVideo.currentTime + seconds);
      setTimeout(captureAndSendFrameToESP, 100);
    }

    function onVideoScrub(val) {
      if (!activeVideo.src) return;
      activeVideo.currentTime = parseFloat(val);
      updateVideoTimeDisplay();
      setTimeout(captureAndSendFrameToESP, 60);
    }

    function onVideoSpeedChange(val) {
      if (activeVideo) activeVideo.playbackRate = parseFloat(val);
    }

    function toggleVideoLoop() {
      isVideoLoop = !isVideoLoop;
      if (activeVideo) activeVideo.loop = isVideoLoop;
      document.getElementById('btnVideoLoop').classList.toggle('active', isVideoLoop);
    }

    function updateVideoTimeDisplay() {
      const cur = formatTime(activeVideo.currentTime || 0);
      const dur = formatTime(activeVideo.duration || 0);
      document.getElementById('videoTimeDisplay').textContent = `${cur} / ${dur}`;
    }

    function formatTime(sec) {
      const m = Math.floor(sec / 60);
      const s = Math.floor(sec % 60);
      return `${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`;
    }

    // =========================================================================
    // FRAME CAPTURE & DISPATCH TO ESP32-S3 (/infer_frame)
    // =========================================================================
    function startFrameInferenceLoop() {
      if (inferTimerId) clearInterval(inferTimerId);
      // Sends frame to ESP32 every 180ms (~5-6 FPS edge inference)
      inferTimerId = setInterval(captureAndSendFrameToESP, 180);
    }

    function stopFrameInferenceLoop() {
      if (inferTimerId) {
        clearInterval(inferTimerId);
        inferTimerId = null;
      }
      isPostingFrame = false;
    }

    async function captureAndSendFrameToESP() {
      if (activeSource === 'esp' || isPostingFrame) return;
      if (!activeVideo.videoWidth || !activeVideo.videoHeight) return;
      if (activeSource === 'video' && activeVideo.paused && !isScanningLocal) return;

      isPostingFrame = true;
      const startTime = performance.now();

      try {
        // Aspect-preserving letterbox fit: preserves full vertical/portrait mobile videos without clipping
        const vw = activeVideo.videoWidth;
        const vh = activeVideo.videoHeight;
        let dx = 0, dy = 0, dw = 128, dh = 128;
        if (vw > vh) {
          dh = Math.round(128 * (vh / vw));
          dy = Math.round((128 - dh) / 2);
        } else if (vh > vw) {
          dw = Math.round(128 * (vw / vh));
          dx = Math.round((128 - dw) / 2);
        }

        // Native model resolution (128x128) - zero distortion, blazing fast network transfer
        inferCanvas.width = 128;
        inferCanvas.height = 128;
        inferCtx.fillStyle = '#111827';
        inferCtx.fillRect(0, 0, 128, 128);

        // Original feed without software night-filter overlay
        inferCtx.filter = 'none';
        inferCtx.drawImage(activeVideo, 0, 0, vw, vh, dx, dy, dw, dh);
        inferCtx.filter = 'none';

        // Convert canvas to JPEG blob (ultra-compact 128x128 JPEG ~3-4 KB)
        const blob = await new Promise(resolve => inferCanvas.toBlob(resolve, 'image/jpeg', 0.88));
        if (!blob) { isPostingFrame = false; return; }

        // Send to ESP32 /infer_frame for 100% on-device embedded inference
        const resp = await fetch('/infer_frame?vision_mode=' + currentVisionMode, {
          method: 'POST',
          body: blob,
          headers: { 'Content-Type': 'image/jpeg' }
        });

        if (resp.ok) {
          const d = await resp.json();
          handleInferenceResult(d, performance.now() - startTime);
        }
      } catch (err) {
        console.warn('[INFER] Frame send error:', err);
      } finally {
        isPostingFrame = false;
        frameCount++;
        const now = performance.now();
        if (now - lastFpsCheck >= 1000) {
          const fps = ((frameCount * 1000) / (now - lastFpsCheck)).toFixed(1);
          document.getElementById('fpsVal').textContent = fps + ' FPS';
          frameCount = 0;
          lastFpsCheck = now;
        }
      }
    }

    function handleInferenceResult(d, roundtripMs) {
      // Exponential Moving Average (EMA) filter (alpha = 0.60) to eliminate single-frame noise & stabilize output
      const rawHuman = d.human || 0.0;
      const rawDog   = d.dog || 0.0;
      const rawTiger = d.tiger || 0.0;
      const rawBear  = d.bear || 0.0;

      smoothHuman = (smoothHuman === 0.0) ? rawHuman : (0.60 * rawHuman + 0.40 * smoothHuman);
      smoothDog   = (smoothDog === 0.0)   ? rawDog   : (0.60 * rawDog   + 0.40 * smoothDog);
      smoothTiger = (smoothTiger === 0.0) ? rawTiger : (0.60 * rawTiger + 0.40 * smoothTiger);
      smoothBear  = (smoothBear === 0.0)  ? rawBear  : (0.60 * rawBear  + 0.40 * smoothBear);

      latestHuman = smoothHuman;
      latestDog   = smoothDog;
      latestTiger = smoothTiger;
      latestBear  = smoothBear;

      // Track peak confidences during 5-second environment scan
      if (isScanningLocal) {
        if (latestHuman > localScanPeakHuman) localScanPeakHuman = latestHuman;
        if (latestDog   > localScanPeakDog)   localScanPeakDog   = latestDog;
        if (latestTiger > localScanPeakTiger) localScanPeakTiger = latestTiger;
        if (latestBear  > localScanPeakBear)  localScanPeakBear  = latestBear;
      }

      // Multi-class Argmax Decision Rule: Select highest confidence above userThreshold
      let code = 'NONE';
      const thresh = userThreshold;
      let maxConf = 0.0;
      const candidates = [
        { name: 'HUMAN', conf: latestHuman },
        { name: 'DOG',   conf: latestDog },
        { name: 'TIGER', conf: latestTiger },
        { name: 'BEAR',  conf: latestBear }
      ];
      for (const c of candidates) {
        if (c.conf >= thresh && c.conf > maxConf) {
          maxConf = c.conf;
          code = c.name;
        }
      }

      if (!isScanningLocal) {
        currentStatusCode = code;
        let text = 'READY: CLICK SCAN OR PRESS \'R\'';
        if (code === 'HUMAN') text = `HUMAN DETECTED (${latestHuman.toFixed(1)}%)`;
        else if (code === 'DOG') text = `DOG DETECTED (${latestDog.toFixed(1)}%)`;
        else if (code === 'TIGER') text = `🐅 TIGER DETECTED (${latestTiger.toFixed(1)}%)`;
        else if (code === 'BEAR') text = `🐻 BEAR DETECTED (${latestBear.toFixed(1)}%)`;

        if (d && d.uploaded) {
          text += ' ☁️ [SENT TO SERVER]';
        }

        const banner = document.getElementById('statusBanner');
        banner.className = 'status-banner status-' + code;
        banner.textContent = text;

        const hudBadge = document.getElementById('hudBadge');
        hudBadge.className = 'hud-top-right status-' + code;
        hudBadge.textContent = (code === 'NONE') ? "READY [PRESS 'R']" : (d && d.uploaded ? code + ' ☁️' : code);
      }

      // Update Target Meters
      document.getElementById('humanVal').textContent = latestHuman.toFixed(1) + '%';
      document.getElementById('humanBar').style.width = Math.min(100, Math.max(0, latestHuman)) + '%';

      document.getElementById('dogVal').textContent = latestDog.toFixed(1) + '%';
      document.getElementById('dogBar').style.width = Math.min(100, Math.max(0, latestDog)) + '%';

      document.getElementById('tigerVal').textContent = latestTiger.toFixed(1) + '%';
      document.getElementById('tigerBar').style.width = Math.min(100, Math.max(0, latestTiger)) + '%';

      document.getElementById('bearVal').textContent = latestBear.toFixed(1) + '%';
      document.getElementById('bearBar').style.width = Math.min(100, Math.max(0, latestBear)) + '%';

      // KPI Telemetry
      document.getElementById('kpiTotal').textContent = Math.round(roundtripMs) + ' ms';
      document.getElementById('kpiInfer').textContent = (d.infer_ms || '--') + ' ms';
      document.getElementById('kpiPreproc').textContent = (d.preproc_ms || '--') + ' ms';
      document.getElementById('kpiPeak').textContent = (isScanningLocal ? localScanPeakHuman : latestHuman).toFixed(0) + ' %';

      // Draw high-tech HUD Reticle / Bounding Box
      drawTargetHudReticle(code);

      // Sound & Log
      if (code !== 'NONE' && code !== lastStatusCode) {
        playBeep(code);
        addTimelineEvent({
          status_code: code,
          total_ms: Math.round(roundtripMs),
          uploaded: (d && d.uploaded)
        });
      }
      lastStatusCode = code;
    }

    let hudExpireAt = 0;
    let wasScanning = false;

    function drawTargetHudReticle(code, isScanningFlag) {
      syncHudCanvas();
      const w = hudCanvas.width;
      const h = hudCanvas.height;
      hudCtx.clearRect(0, 0, w, h);

      const detectedSet = new Set(['HUMAN', 'DOG', 'TIGER', 'BEAR', 'MULTI']);
      if (!code || !detectedSet.has(code)) {
        return;
      }

      if (!isScanningFlag && hudExpireAt > 0 && Date.now() > hudExpireAt) {
        return;
      }

      let color = '#10b981'; // Human
      let label = `HUMAN (${latestHuman.toFixed(0)}%)`;
      if (code === 'DOG') { color = '#f59e0b'; label = `DOG (${latestDog.toFixed(0)}%)`; }
      else if (code === 'TIGER') { color = '#ff6b00'; label = `TIGER (${latestTiger.toFixed(0)}%)`; }
      else if (code === 'BEAR') { color = '#6366f1'; label = `BEAR (${latestBear.toFixed(0)}%)`; }
      else if (code === 'MULTI') { color = '#ec4899'; label = `MULTI-TARGET`; }

      // Central detection targeting grid (3x3 cells)
      const boxW = Math.min(w * 0.72, h * 0.72);
      const boxH = boxW;
      const bx = (w - boxW) / 2;
      const by = (h - boxH) / 2;

      hudCtx.save();
      hudCtx.strokeStyle = color;
      hudCtx.globalAlpha = 0.45;
      hudCtx.lineWidth = 1;
      hudCtx.setLineDash([4, 4]);

      // Vertical & horizontal internal grid lines
      for (let i = 1; i <= 2; i++) {
        const gx = bx + (boxW * i) / 3;
        const gy = by + (boxH * i) / 3;
        hudCtx.beginPath();
        hudCtx.moveTo(gx, by); hudCtx.lineTo(gx, by + boxH);
        hudCtx.stroke();
        hudCtx.beginPath();
        hudCtx.moveTo(bx, gy); hudCtx.lineTo(bx + boxW, gy);
        hudCtx.stroke();
      }
      hudCtx.restore();

      // Subtle outer dashed grid border + crisp corner ticks
      hudCtx.save();
      hudCtx.strokeStyle = color;
      hudCtx.globalAlpha = 0.35;
      hudCtx.lineWidth = 1;
      hudCtx.setLineDash([6, 6]);
      hudCtx.strokeRect(bx, by, boxW, boxH);
      hudCtx.restore();

      hudCtx.strokeStyle = color;
      hudCtx.lineWidth = 2.5;
      const corner = boxW * 0.14;
      hudCtx.beginPath();
      hudCtx.moveTo(bx, by + corner); hudCtx.lineTo(bx, by); hudCtx.lineTo(bx + corner, by);
      hudCtx.stroke();
      hudCtx.beginPath();
      hudCtx.moveTo(bx + boxW - corner, by); hudCtx.lineTo(bx + boxW, by); hudCtx.lineTo(bx + boxW, by + corner);
      hudCtx.stroke();
      hudCtx.beginPath();
      hudCtx.moveTo(bx, by + boxH - corner); hudCtx.lineTo(bx, by + boxH); hudCtx.lineTo(bx + corner, by + boxH);
      hudCtx.stroke();
      hudCtx.beginPath();
      hudCtx.moveTo(bx + boxW - corner, by + boxH); hudCtx.lineTo(bx + boxW, by + boxH); hudCtx.lineTo(bx + boxW, by + boxH - corner);
      hudCtx.stroke();

      // Label background & text
      hudCtx.fillStyle = color;
      hudCtx.font = 'bold 12px monospace';
      const textWidth = hudCtx.measureText(label).width;
      hudCtx.fillRect(bx, by - 22, textWidth + 14, 20);

      hudCtx.fillStyle = '#000';
      hudCtx.fillText(label, bx + 7, by - 7);
    }

    function clearHud() {
      hudCtx.clearRect(0, 0, hudCanvas.width, hudCanvas.height);
    }

    // =========================================================================
    // 5-SECOND ON-DEMAND SCAN
    // =========================================================================
    function triggerScan() {
      if (isScanningLocal) return;

      isScanningLocal = true;
      scanStartTime = performance.now();
      videoViewport.classList.add('scanning-active');
      btnScan.classList.add('scanning');
      scanProgWrap.style.display = 'block';
      scanProgFill.style.width = '0%';

      localScanPeakHuman = 0.0;
      localScanPeakDog = 0.0;
      localScanPeakTiger = 0.0;
      localScanPeakBear = 0.0;

      // Tell ESP32 to trigger scan
      fetch('/control?scan=1&duration=5000').catch(()=>{});

      if (scanTimer) clearInterval(scanTimer);
      scanTimer = setInterval(() => {
        const elapsed = performance.now() - scanStartTime;
        const progress = Math.min(100, (elapsed / SCAN_DURATION_MS) * 100);
        const remainingSec = Math.max(0, ((SCAN_DURATION_MS - elapsed) / 1000)).toFixed(1);

        scanProgFill.style.width = progress + '%';
        scanBtnText.textContent = `Scanning... ${remainingSec}s`;

        if (elapsed >= SCAN_DURATION_MS) {
          clearInterval(scanTimer);
          isScanningLocal = false;
          videoViewport.classList.remove('scanning-active');
          btnScan.classList.remove('scanning');
          scanBtnText.textContent = 'Scan Environment (5s)';
          setTimeout(() => { scanProgWrap.style.display = 'none'; }, 600);

          // Evaluate confirmed verdict
          if (activeSource !== 'esp') {
            const thresh = userThreshold;
            let finalCode = 'CLEAR';
            let finalText = 'SCAN COMPLETE: ENVIRONMENT CLEAR';

            if (localScanPeakTiger >= thresh) {
              finalCode = 'TIGER';
              finalText = `SCAN COMPLETE: TIGER CONFIRMED (${localScanPeakTiger.toFixed(1)}%)`;
            } else if (localScanPeakBear >= thresh) {
              finalCode = 'BEAR';
              finalText = `SCAN COMPLETE: BEAR CONFIRMED (${localScanPeakBear.toFixed(1)}%)`;
            } else if (localScanPeakHuman >= thresh) {
              finalCode = 'HUMAN';
              finalText = `SCAN COMPLETE: HUMAN CONFIRMED (${localScanPeakHuman.toFixed(1)}%)`;
            } else if (localScanPeakDog >= thresh) {
              finalCode = 'DOG';
              finalText = `SCAN COMPLETE: DOG CONFIRMED (${localScanPeakDog.toFixed(1)}%)`;
            }

            const banner = document.getElementById('statusBanner');
            banner.className = 'status-banner status-' + finalCode;
            banner.textContent = finalText;

            const hudBadge = document.getElementById('hudBadge');
            hudBadge.className = 'hud-top-right status-' + finalCode;
            hudBadge.textContent = finalCode;

            playBeep(finalCode);
            addTimelineEvent({ status_code: finalCode, total_ms: 5000 });
          }
        }
      }, 50);
    }

    // Keyboard shortcut: Press 'R' to trigger 5-second environment scan
    window.addEventListener('keydown', (e) => {
      if ((e.key === 'r' || e.key === 'R') && !e.repeat && document.activeElement.tagName !== 'INPUT' && document.activeElement.tagName !== 'SELECT') {
        e.preventDefault();
        triggerScan();
      }
    });

    // =========================================================================
    // GENERAL CONTROLS & CAMERA DSP
    // =========================================================================
    function onResChange(val) { fetch('/control?framesize=' + val).catch(()=>{}); }
    function onSharpChange(val) {
      document.getElementById('sharpDisplay').textContent = (val > 0 ? '+' : '') + val;
      fetch('/control?sharpness=' + val).catch(()=>{});
    }

    function onFilterChange() {
      const sat = document.getElementById('satSlider').value;
      const bri = document.getElementById('brightSlider').value;
      const con = document.getElementById('contSlider').value;

      document.getElementById('satDisplay').textContent = sat + '%';
      document.getElementById('brightDisplay').textContent = bri + '%';
      document.getElementById('contDisplay').textContent = con + '%';

      const filterVal = `contrast(${con / 100}) brightness(${bri / 100}) saturate(${sat / 100})`;
      streamImg.style.filter = filterVal;
      activeVideo.style.filter = filterVal;
    }

    function applyClarityPreset(resVal, sharpVal, sat, bri, con) {
      const resSelect = document.getElementById('resSelect');
      resSelect.value = resVal;
      onResChange(resVal);
      document.getElementById('sharpSlider').value = sharpVal;
      onSharpChange(sharpVal);
      document.getElementById('satSlider').value = sat;
      document.getElementById('brightSlider').value = bri;
      document.getElementById('contSlider').value = con;
      onFilterChange();
    }
    onFilterChange();

    function toggleMode() {
      isContinuous = !isContinuous;
      const btn = document.getElementById('btnMode');
      if (isContinuous) {
        btn.textContent = '🔄 Mode: Continuous Live';
        btn.classList.add('active');
        fetch('/control?mode=continuous').catch(()=>{});
      } else {
        btn.textContent = '⏱️ Mode: 5s On-Demand';
        btn.classList.remove('active');
        fetch('/control?mode=ondemand').catch(()=>{});
      }
    }

    function toggleStream() {
      if (activeSource === 'esp') {
        streaming = !streaming;
        const btn = document.getElementById('btnPlayPause');
        btn.textContent = streaming ? '⏸ Pause Feed' : '▶ Resume Feed';
        if (streaming) fetchNextFrame();
      } else if (activeSource === 'webcam') {
        toggleWebcamStreaming();
      } else if (activeSource === 'video') {
        toggleVideoPlay();
      }
    }

    function toggleSound() {
      soundEnabled = !soundEnabled;
      const btn = document.getElementById('btnSound');
      btn.classList.toggle('active', soundEnabled);
      btn.textContent = soundEnabled ? '🔔 Alert Sound: ON' : '🔕 Alert Sound: OFF';
      if (soundEnabled && !audioCtx) {
        audioCtx = new (window.AudioContext || window.webkitAudioContext)();
      }
    }

    function playBeep(type) {
      if (!soundEnabled) return;
      try {
        if (!audioCtx) audioCtx = new (window.AudioContext || window.webkitAudioContext)();
        if (audioCtx.state === 'suspended') audioCtx.resume();
        const osc = audioCtx.createOscillator();
        const gain = audioCtx.createGain();
        osc.type = 'sine';
        let freq = 750;
        if (type === 'HUMAN') freq = 820;
        else if (type === 'DOG') freq = 580;
        else if (type === 'TIGER') freq = 950;
        else if (type === 'BEAR') freq = 420;
        else if (type === 'CLEAR') freq = 440;

        osc.frequency.setValueAtTime(freq, audioCtx.currentTime);
        gain.gain.setValueAtTime(0.18, audioCtx.currentTime);
        gain.gain.exponentialRampToValueAtTime(0.001, audioCtx.currentTime + 0.25);
        osc.connect(gain);
        gain.connect(audioCtx.destination);
        osc.start();
        osc.stop(audioCtx.currentTime + 0.25);
      } catch(e) {}
    }

    function captureSnapshot() {
      const a = document.createElement('a');
      if (activeSource === 'esp') {
        a.href = '/snapshot?download=1&t=' + Date.now();
      } else {
        inferCanvas.width = 640;
        inferCanvas.height = 480;
        inferCtx.clearRect(0, 0, 640, 480);
        inferCtx.filter = 'none';
        inferCtx.drawImage(activeVideo, 0, 0, 640, 480);
        inferCtx.filter = 'none';
        a.href = inferCanvas.toDataURL('image/jpeg', 0.92);
      }
      const pfx = (currentVisionMode === 'night') ? 'IR_NIGHT_SNAPSHOT' : 'DAY_SNAPSHOT';
      a.download = `${pfx}_${activeSource}_${currentStatusCode}_${Date.now()}.jpg`;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
    }

    // HTML5 Video Recording Engine (Records live IR video clips with target reticles)
    let mediaRecorder = null;
    let recordedChunks = [];
    let isRecording = false;
    let recordTimer = null;
    let recordStartTime = 0;

    function toggleVideoRecording() {
      if (isRecording) {
        stopVideoRecording();
      } else {
        startVideoRecording();
      }
    }

    function startVideoRecording() {
      const recCanvas = document.createElement('canvas');
      recCanvas.width = 640;
      recCanvas.height = 480;
      const recCtx = recCanvas.getContext('2d');

      let stream = recCanvas.captureStream(25);
      recordedChunks = [];

      try {
        const mime = MediaRecorder.isTypeSupported('video/webm;codecs=vp9') ? 'video/webm;codecs=vp9' :
                     MediaRecorder.isTypeSupported('video/webm') ? 'video/webm' : 'video/mp4';
        mediaRecorder = new MediaRecorder(stream, { mimeType: mime });
      } catch(e) {
        try { mediaRecorder = new MediaRecorder(stream); } catch(err) {
          alert('Video recording not supported in this browser.');
          return;
        }
      }

      mediaRecorder.ondataavailable = (e) => {
        if (e.data && e.data.size > 0) recordedChunks.push(e.data);
      };

      mediaRecorder.onstop = () => {
        const blob = new Blob(recordedChunks, { type: mediaRecorder.mimeType || 'video/webm' });
        const url = URL.createObjectURL(blob);
        const a = document.createElement('a');
        a.href = url;
        const prefix = (currentVisionMode === 'night') ? 'IR_NIGHT_VIDEO' : 'DAY_VIDEO';
        a.download = `${prefix}_${activeSource}_${currentStatusCode}_${Date.now()}.webm`;
        document.body.appendChild(a);
        a.click();
        document.body.removeChild(a);
      };

      mediaRecorder.start(100);
      isRecording = true;
      recordStartTime = performance.now();
      const btn = document.getElementById('btnRecordVideo');
      if (btn) {
        btn.classList.add('recording');
        btn.textContent = '⏹ Stop REC (00:00)';
      }

      recordTimer = setInterval(() => {
        recCtx.clearRect(0, 0, 640, 480);
        recCtx.filter = 'none';
        if (activeSource === 'esp') {
          if (streamImg.complete && streamImg.naturalWidth > 0) {
            recCtx.drawImage(streamImg, 0, 0, 640, 480);
          }
        } else {
          if (activeVideo.videoWidth > 0) {
            recCtx.drawImage(activeVideo, 0, 0, 640, 480);
          }
        }
        recCtx.filter = 'none';

        // Stamp HUD Reticle & timestamp onto recorded video
        if (hudCanvas.width > 0 && hudCanvas.height > 0) {
          recCtx.drawImage(hudCanvas, 0, 0, 640, 480);
        }

        const elapsedSec = Math.floor((performance.now() - recordStartTime) / 1000);
        const m = String(Math.floor(elapsedSec / 60)).padStart(2, '0');
        const s = String(elapsedSec % 60).padStart(2, '0');
        if (btn) btn.textContent = `⏹ Stop REC (${m}:${s})`;
      }, 40); // 25 FPS recording loop
    }

    function stopVideoRecording() {
      if (!isRecording) return;
      isRecording = false;
      if (recordTimer) clearInterval(recordTimer);
      if (mediaRecorder && mediaRecorder.state !== 'inactive') {
        mediaRecorder.stop();
      }
      const btn = document.getElementById('btnRecordVideo');
      if (btn) {
        btn.classList.remove('recording');
        btn.textContent = '🎥 Record IR Video';
      }
    }

    function toggleVisionMode() {
      const next = (currentVisionMode === 'day') ? 'night' : 'day';
      fetch('/control?vision_mode=' + next)
        .then(() => {
          currentVisionMode = next;
          renderVisionModeButton();
        }).catch(() => {});
    }

    function saveNightCamIp() {
      const inp = document.getElementById('nightCamIpInput');
      if (!inp) return;
      const ip = inp.value.trim();
      if (!ip) return;
      fetch('/control?night_cam_ip=' + encodeURIComponent(ip))
        .then(() => {
          const st = document.getElementById('nightCamStatus');
          if (st) st.textContent = 'Saved: ' + ip;
        }).catch(() => {});
    }

    function renderVisionModeButton() {
      const btn = document.getElementById('btnVisionMode');
      const srcTag = document.getElementById('sourceTag');
      if (!btn) return;
      streamImg.style.filter = 'none';
      activeVideo.style.filter = 'none';
      if (currentVisionMode === 'day') {
        btn.innerHTML = '☀️ DAY-VISION (RGB)';
        btn.className = 'btn btn-vision-day';
        if (srcTag && activeSource === 'esp') srcTag.textContent = 'ESP32-S3 (DAY)';
      } else {
        btn.innerHTML = '🌙 NIGHT-VISION (ESP-CAM)';
        btn.className = 'btn btn-vision-night';
        if (srcTag && activeSource === 'esp') srcTag.textContent = 'ESP-CAM (NIGHT)';
      }
    }

    function toggleFullscreen() {
      const elem = document.getElementById('videoViewport');
      if (!document.fullscreenElement) elem.requestFullscreen().catch(()=>{});
      else document.exitFullscreen();
    }

    let vflipState = 1;
    let hmirrorState = 0;
    function toggleVFlip() {
      vflipState = vflipState ? 0 : 1;
      fetch('/control?vflip=' + vflipState).catch(()=>{});
    }
    function toggleHMirror() {
      hmirrorState = hmirrorState ? 0 : 1;
      fetch('/control?hmirror=' + hmirrorState).catch(()=>{});
    }
    function onThreshChange(val) {
      userThreshold = parseInt(val);
      document.getElementById('threshDisplay').textContent = userThreshold + '%';
      fetch('/control?thresh=' + userThreshold).catch(()=>{});
    }

    // High-speed ESP32 Snapshot stream loop
    let isFetchingFrame = false;
    function fetchNextFrame() {
      if (!streaming || isFetchingFrame || activeSource !== 'esp') return;
      isFetchingFrame = true;

      const nextImg = new Image();
      const watchdog = setTimeout(() => {
        isFetchingFrame = false;
        if (streaming && activeSource === 'esp') setTimeout(fetchNextFrame, 100);
      }, 2500);

      nextImg.onload = () => {
        clearTimeout(watchdog);
        streamImg.src = nextImg.src;
        isFetchingFrame = false;
        frameCount++;
        const now = performance.now();
        if (now - lastFpsCheck >= 1000) {
          const fps = ((frameCount * 1000) / (now - lastFpsCheck)).toFixed(1);
          document.getElementById('fpsVal').textContent = fps + ' FPS';
          frameCount = 0;
          lastFpsCheck = now;
        }
        if (streaming && activeSource === 'esp') setTimeout(fetchNextFrame, 30);
      };

      nextImg.onerror = () => {
        clearTimeout(watchdog);
        isFetchingFrame = false;
        if (streaming && activeSource === 'esp') setTimeout(fetchNextFrame, 150);
      };

      nextImg.src = '/snapshot?t=' + Date.now();
    }

    // Live Telemetry status polling from ESP32
    async function updateStatus() {
      if (activeSource !== 'esp') return; // In webcam/video mode, telemetry updates via /infer_frame responses
      try {
        const res = await fetch('/status');
        if (!res.ok) return;
        const d = await res.json();

        latestHuman = d.human_score || 0.0;
        latestDog   = d.dog_score || 0.0;
        latestTiger = d.tiger_score || 0.0;
        latestBear  = d.bear_score || 0.0;

        if (d.vision_mode && d.vision_mode !== currentVisionMode) {
          currentVisionMode = d.vision_mode;
          renderVisionModeButton();
        }
        const nightInp = document.getElementById('nightCamIpInput');
        if (nightInp && d.night_cam_ip && document.activeElement !== nightInp) {
          nightInp.value = d.night_cam_ip;
        }
        const nightSt = document.getElementById('nightCamStatus');
        if (nightSt && currentVisionMode === 'night') {
          nightSt.textContent = d.night_cam_connected ? 'Connected' : 'Waiting...';
        }

        currentStatusCode = d.status_code;
        const banner = document.getElementById('statusBanner');
        banner.className = 'status-banner status-' + currentStatusCode;
        banner.textContent = d.status_text;

        const hudBadge = document.getElementById('hudBadge');
        hudBadge.className = 'hud-top-right status-' + currentStatusCode;
        hudBadge.textContent = (currentStatusCode === 'NONE') ? "READY [PRESS 'R']" : currentStatusCode;

        // Update target meters
        document.getElementById('humanVal').textContent = latestHuman.toFixed(1) + '%';
        document.getElementById('humanBar').style.width = Math.min(100, Math.max(0, latestHuman)) + '%';

        document.getElementById('dogVal').textContent = latestDog.toFixed(1) + '%';
        document.getElementById('dogBar').style.width = Math.min(100, Math.max(0, latestDog)) + '%';

        document.getElementById('tigerVal').textContent = latestTiger.toFixed(1) + '%';
        document.getElementById('tigerBar').style.width = Math.min(100, Math.max(0, latestTiger)) + '%';

        document.getElementById('bearVal').textContent = latestBear.toFixed(1) + '%';
        document.getElementById('bearBar').style.width = Math.min(100, Math.max(0, latestBear)) + '%';

        // KPI Telemetry
        document.getElementById('kpiTotal').textContent = d.total_ms + ' ms';
        document.getElementById('kpiInfer').textContent = d.infer_ms + ' ms';
        document.getElementById('kpiPreproc').textContent = d.preproc_ms + ' ms';
        document.getElementById('kpiPeak').textContent = (d.peak_human || 0).toFixed(0) + ' %';

        const scanningNow = Boolean(d.is_scanning);
        if (scanningNow) {
          wasScanning = true;
          hudExpireAt = 0;
        } else if (wasScanning) {
          wasScanning = false;
          hudExpireAt = Date.now() + 5000; // Hide resultant grid 5s after 5s scan completes
        } else if (currentStatusCode !== lastStatusCode && ['HUMAN', 'DOG', 'TIGER', 'BEAR', 'MULTI'].includes(currentStatusCode)) {
          hudExpireAt = Date.now() + 5000;
        }

        drawTargetHudReticle(currentStatusCode, scanningNow);

        if (currentStatusCode !== 'NONE' && currentStatusCode !== lastStatusCode) {
          playBeep(currentStatusCode);
          addTimelineEvent(d);
        }
        lastStatusCode = currentStatusCode;
      } catch (err) {}
    }

    function addTimelineEvent(d) {
      const box = document.getElementById('timelineList');
      const timeStr = new Date().toLocaleTimeString();
      const div = document.createElement('div');
      div.className = 'timeline-item';
      let code = d.status_code || currentStatusCode;
      let detail = `Human: ${latestHuman.toFixed(0)}%`;
      if (code === 'DOG') detail = `Dog: ${latestDog.toFixed(0)}%`;
      else if (code === 'TIGER') detail = `Tiger: ${latestTiger.toFixed(0)}%`;
      else if (code === 'BEAR') detail = `Bear: ${latestBear.toFixed(0)}%`;
      else if (code === 'CLEAR') detail = `All Targets Clear`;
      else if (code === 'SCANNING') detail = `Scanning 5s...`;
      if (d.uploaded) detail += ' ☁️ [Sent]';

      const tagClass = 'tag-' + code;
      div.innerHTML = `<span>${timeStr} <strong>[${code}]</strong> ${detail}</span><span class="badge-tag ${tagClass}">${d.total_ms || 0}ms</span>`;
      box.insertBefore(div, box.firstChild);
      while (box.children.length > 25) {
        box.removeChild(box.lastChild);
      }
    }

    // Start streaming loops
    fetchNextFrame();
    setInterval(updateStatus, 250);
  </script>
</body>
</html>
)rawliteral";

// ==============================================================================
// HTTP WEB SERVER ROUTE HANDLERS
// ==============================================================================
static void handleRoot() {
    DUAL_PRINTLN("[HTTP] >>> Web Dashboard requested! Streaming 68KB in stable chunks... <<<");
    const size_t total_len = sizeof(INDEX_HTML) - 1;
    server.setContentLength(total_len);
    server.send(200, "text/html", "");

    WiFiClient client = server.client();
    const size_t chunk_size = 1460; // 1 TCP MSS segment (Zero lwIP buffer overflow)
    for (size_t offset = 0; offset < total_len; offset += chunk_size) {
        size_t len = (offset + chunk_size <= total_len) ? chunk_size : (total_len - offset);
        client.write_P(INDEX_HTML + offset, len);
        delay(1);
    }
    DUAL_PRINTLN("[HTTP] >>> Web Dashboard 100% delivered to browser! <<<");
}

static void handleStatus() {
    String status_code = "NONE";
    String status_text = "READY: PRESS 'R' OR CLICK SCAN";

    const float thresh = g_confidence_threshold_user;

    if (g_scan_active) {
        status_code = "SCANNING";
        float remaining_s = (float)(g_scan_duration_ms > (millis() - g_scan_start_millis) ? g_scan_duration_ms - (millis() - g_scan_start_millis) : 0) / 1000.0f;
        char buf[64];
        snprintf(buf, sizeof(buf), "SCANNING ENVIRONMENT... (%.1fs REMAINING)", remaining_s);
        status_text = String(buf);
    } else if (g_scan_completed) {
        char buf[80];
        float peak_max = 0.0f;
        String peak_class = "CLEAR";
        if (g_scan_peak_human_conf >= thresh && g_scan_peak_human_conf > peak_max) {
            peak_max = g_scan_peak_human_conf;
            peak_class = "HUMAN";
        }
        if (g_scan_peak_dog_conf >= thresh && g_scan_peak_dog_conf > peak_max) {
            peak_max = g_scan_peak_dog_conf;
            peak_class = "DOG";
        }
        if (g_scan_peak_tiger_conf >= thresh && g_scan_peak_tiger_conf > peak_max) {
            peak_max = g_scan_peak_tiger_conf;
            peak_class = "TIGER";
        }
        if (g_scan_peak_bear_conf >= thresh && g_scan_peak_bear_conf > peak_max) {
            peak_max = g_scan_peak_bear_conf;
            peak_class = "BEAR";
        }

        status_code = peak_class;
        if (peak_class == "CLEAR") {
            snprintf(buf, sizeof(buf), "SCAN COMPLETE: ENVIRONMENT CLEAR");
        } else {
            snprintf(buf, sizeof(buf), "SCAN COMPLETE: %s CONFIRMED (%.1f%%)", peak_class.c_str(), peak_max * 100.0f);
        }
        status_text = String(buf);
    } else if (g_continuous_mode) {
        float live_max = 0.0f;
        String live_class = "NONE";
        if (g_latest_human_conf >= thresh && g_latest_human_conf > live_max) {
            live_max = g_latest_human_conf;
            live_class = "HUMAN";
        }
        if (g_latest_dog_conf >= thresh && g_latest_dog_conf > live_max) {
            live_max = g_latest_dog_conf;
            live_class = "DOG";
        }
        if (g_latest_tiger_conf >= thresh && g_latest_tiger_conf > live_max) {
            live_max = g_latest_tiger_conf;
            live_class = "TIGER";
        }
        if (g_latest_bear_conf >= thresh && g_latest_bear_conf > live_max) {
            live_max = g_latest_bear_conf;
            live_class = "BEAR";
        }

        status_code = live_class;
        if (live_class == "NONE") {
            status_text = "SCANNING ENVIRONMENT (LIVE)... CLEAR";
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "%s DETECTED (LIVE STREAM: %.1f%%)", live_class.c_str(), live_max * 100.0f);
            status_text = String(buf);
        }
    } else {
        status_code = "NONE";
        status_text = "READY: PRESS 'R' OR CLICK SCAN TO SCAN (5s)";
    }

    char json[640];
    snprintf(json, sizeof(json),
        "{"
        "\"status_code\":\"%s\","
        "\"status_text\":\"%s\","
        "\"vision_mode\":\"%s\","
        "\"night_cam_ip\":\"%s\","
        "\"night_cam_connected\":%s,"
        "\"human_score\":%.1f,"
        "\"dog_score\":%.1f,"
        "\"tiger_score\":%.1f,"
        "\"bear_score\":%.1f,"
        "\"threshold\":%.0f,"
        "\"preproc_ms\":%u,"
        "\"infer_ms\":%u,"
        "\"total_ms\":%u,"
        "\"psram_free_kb\":%u,"
        "\"uptime_s\":%lu,"
        "\"wifi_rssi\":%d,"
        "\"is_scanning\":%s,"
        "\"peak_human\":%.1f"
        "}",
        status_code.c_str(),
        status_text.c_str(),
        (g_active_vision_mode == MODE_NIGHT_VISION) ? "night" : "day",
        g_night_cam_ip.c_str(),
        g_night_cam_connected ? "true" : "false",
        g_latest_human_conf * 100.0f,
        g_latest_dog_conf   * 100.0f,
        g_latest_tiger_conf * 100.0f,
        g_latest_bear_conf  * 100.0f,
        g_confidence_threshold_user * 100.0f,
        (unsigned int)g_latest_preproc_ms,
        (unsigned int)g_latest_infer_ms,
        (unsigned int)g_latest_total_ms,
        (unsigned int)(ESP.getFreePsram() / 1024),
        (unsigned long)(millis() / 1000),
        (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0,
        (g_scan_active || g_continuous_mode) ? "true" : "false",
        g_scan_peak_human_conf * 100.0f
    );

    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", json);
}

// Fully decoupled snapshot handler: copies frame in 0.02ms, releases mutex BEFORE network I/O
static void handleSnapshot() {
    if (!g_latest_jpg_buf || g_latest_jpg_len == 0 || !g_http_jpg_buf) {
        server.send(503, "text/plain", "Waiting for camera frame...");
        return;
    }

    size_t send_len = 0;
    // Mutex held for ONLY ~0.02ms for memory copy - never during socket write!
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
        send_len = g_latest_jpg_len;
        if (send_len > 0 && send_len <= MAX_JPG_BUF_SIZE) {
            memcpy(g_http_jpg_buf, g_latest_jpg_buf, send_len);
        } else {
            send_len = 0;
        }
        xSemaphoreGive(g_snapshot_mutex);
    } else {
        server.send(503, "text/plain", "Camera busy");
        return;
    }

    if (send_len == 0) {
        server.send(503, "text/plain", "Frame empty");
        return;
    }

    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.setContentLength(send_len);
    server.send(200, "image/jpeg", "");
    server.client().write(g_http_jpg_buf, send_len);
}

// MJPEG Stream handler with cooperative yielding to prevent starving loop()
static void handleStream() {
    WiFiClient client = server.client();
    client.print("HTTP/1.1 200 OK\r\n"
                 "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
                 "Access-Control-Allow-Origin: *\r\n"
                 "Connection: close\r\n\r\n");

    int max_frames = 150; // Cooperative stream duration so web server handleClient() is never permanently starved
    while (client.connected() && max_frames-- > 0) {
        size_t send_len = 0;
        if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            send_len = g_latest_jpg_len;
            if (send_len > 0 && send_len <= MAX_JPG_BUF_SIZE && g_http_jpg_buf) {
                memcpy(g_http_jpg_buf, g_latest_jpg_buf, send_len);
            } else {
                send_len = 0;
            }
            xSemaphoreGive(g_snapshot_mutex);
        }

        if (send_len > 0) {
            client.printf("--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", (unsigned int)send_len);
            client.write(g_http_jpg_buf, send_len);
            client.print("\r\n");
        }
        vTaskDelay(pdMS_TO_TICKS(40)); // ~25 FPS smooth streaming
    }
}

static void apply_camera_vision_mode(int mode) {
#if defined(IR_ILLUMINATOR_PIN) && (IR_ILLUMINATOR_PIN >= 0)
    digitalWrite(IR_ILLUMINATOR_PIN, (mode == MODE_NIGHT_VISION) ? HIGH : LOW);
#endif
    sensor_t* s = esp_camera_sensor_get();
    if (!s) return;

#if defined(ENABLE_EXTERNAL_NIGHT_CAM) && (ENABLE_EXTERNAL_NIGHT_CAM == true)
    // Keep onboard ESP32-S3 RGB camera in original Day RGB mode; Night-CAM handles IR grayscale
    s->set_special_effect(s, 0);
    s->set_gainceiling(s, (gainceiling_t)GAINCEILING_4X);
    s->set_brightness(s, 1);
    s->set_contrast(s, 1);
    s->set_saturation(s, 2);
    s->set_ae_level(s, 1);
    if (mode == MODE_NIGHT_VISION) {
        DUAL_PRINTLN("[CAMERA] Switched to external Night-Vision ESP-CAM + IR Illuminator");
    } else {
        DUAL_PRINTLN("[CAMERA] Switched to onboard ESP32-S3 RGB Day Camera");
    }
#else
    if (mode == MODE_NIGHT_VISION) {
        s->set_special_effect(s, 2);  // 2 = Grayscale (NoIR infrared capture)
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_32X);
        s->set_brightness(s, 2);
        s->set_contrast(s, 2);
        s->set_saturation(s, -2);
        s->set_ae_level(s, 2);
        s->set_raw_gma(s, 1);
        DUAL_PRINTLN("[CAMERA] Hardware sensor tuned for 🌙 NIGHT-VISION (NoIR Grayscale & 32x Gain Boost)");
    } else {
        s->set_special_effect(s, 0);
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_4X);
        s->set_brightness(s, 1);
        s->set_contrast(s, 1);
        s->set_saturation(s, 2);
        s->set_ae_level(s, 1);
        DUAL_PRINTLN("[CAMERA] Hardware sensor tuned for ☀️ DAY-VISION (Vivid RGB Color)");
    }
#endif
}

static void handleControl() {
    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        if (server.hasArg("framesize")) {
            int fs = server.arg("framesize").toInt();
            if (fs >= 5 && fs <= 11) {
                s->set_framesize(s, (framesize_t)fs);
                DUAL_PRINTF("[CAMERA] Frame resolution changed to framesize: %d\n", fs);
            }
        }
        if (server.hasArg("sharpness")) {
            int sh = server.arg("sharpness").toInt();
            s->set_sharpness(s, sh);
        }
        if (server.hasArg("quality")) {
            int q = server.arg("quality").toInt();
            s->set_quality(s, q);
        }
        if (server.hasArg("vflip")) {
            s->set_vflip(s, server.arg("vflip").toInt());
        }
        if (server.hasArg("hmirror")) {
            s->set_hmirror(s, server.arg("hmirror").toInt());
        }
        if (server.hasArg("brightness")) {
            s->set_brightness(s, server.arg("brightness").toInt());
        }
        if (server.hasArg("contrast")) {
            s->set_contrast(s, server.arg("contrast").toInt());
        }
        if (server.hasArg("saturation")) {
            s->set_saturation(s, server.arg("saturation").toInt());
        }
    }
    if (server.hasArg("thresh")) {
        float val = server.arg("thresh").toFloat() / 100.0f;
        if (val >= 0.10f && val <= 0.95f) {
            g_confidence_threshold_user = val;
            DUAL_PRINTF("[CONFIG] Confidence Threshold updated to: %.0f%%\n", g_confidence_threshold_user * 100.0f);
        }
    }
    if (server.hasArg("source")) {
        String src = server.arg("source");
        if (src == "esp") g_active_video_source = 0;
        else if (src == "webcam") g_active_video_source = 1;
        else if (src == "video") g_active_video_source = 2;
        DUAL_PRINTF("[SOURCE] Video Source set to: %s (%d)\n", src.c_str(), g_active_video_source);
    }
    if (server.hasArg("scan")) {
        uint32_t dur = 5000;
        if (server.hasArg("duration")) {
            dur = server.arg("duration").toInt();
            if (dur < 1000) dur = 1000;
            if (dur > 30000) dur = 30000;
        }
        triggerScan(dur);
    }
    if (server.hasArg("mode")) {
        String mode = server.arg("mode");
        if (mode == "continuous") {
            g_continuous_mode = true;
            DUAL_PRINTLN("[MODE] Continuous Scan Enabled");
        } else {
            g_continuous_mode = false;
            DUAL_PRINTLN("[MODE] 5-Second On-Demand Scan Enabled");
        }
    }
    if (server.hasArg("yolo_human")) {
        g_latest_human_conf = server.arg("yolo_human").toFloat() / 100.0f;
    }
    if (server.hasArg("yolo_dog")) {
        g_latest_dog_conf = server.arg("yolo_dog").toFloat() / 100.0f;
    }
    if (server.hasArg("yolo_tiger")) {
        g_latest_tiger_conf = server.arg("yolo_tiger").toFloat() / 100.0f;
    }
    if (server.hasArg("yolo_bear")) {
        g_latest_bear_conf = server.arg("yolo_bear").toFloat() / 100.0f;
    }
    if (server.hasArg("night_cam_ip")) {
        String new_ip = server.arg("night_cam_ip");
        new_ip.trim();
        if (new_ip.length() >= 7 && new_ip.length() <= 64) {
            g_night_cam_ip = new_ip;
            g_night_cam_connected = false;
            DUAL_PRINTF("[NIGHT-CAM] External ESP32-CAM IP updated to: %s\n", g_night_cam_ip.c_str());
        }
    }
    if (server.hasArg("vision_mode")) {
        String vm = server.arg("vision_mode");
        int target_mode = (vm == "night" || vm == "1") ? MODE_NIGHT_VISION : MODE_DAY_VISION;
        if (target_mode != g_active_vision_mode) {
            g_active_vision_mode = target_mode;
            if (g_inference_mutex && xSemaphoreTake(g_inference_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                g_inference_engine.SwitchModel(target_mode);
                xSemaphoreGive(g_inference_mutex);
            }
            apply_camera_vision_mode(target_mode);
            if (target_mode == MODE_NIGHT_VISION) {
                DUAL_PRINTLN("[AI-SWITCH] Switched to 🌙 NIGHT-VISION (NoIR IR Model + Hardware IR Sensor Tuning)!");
            } else {
                DUAL_PRINTLN("[AI-SWITCH] Switched to ☀️ DAY-VISION (RGB Color Model + Hardware Day Sensor Tuning)!");
            }
        }
    }
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "text/plain", "OK");
}

static size_t g_infer_raw_bytes = 0;

// Raw body handler for chunked / raw binary upload stream (POST /infer_frame)
static void handleInferRaw() {
    HTTPRaw& raw = server.raw();
    if (raw.status == RAW_START) {
        g_infer_raw_bytes = 0;
    } else if (raw.status == RAW_WRITE) {
        if (g_upload_staging_buf && (g_infer_raw_bytes + raw.currentSize <= g_snapshot_buf_size)) {
            memcpy(&g_upload_staging_buf[g_infer_raw_bytes], raw.buf, raw.currentSize);
            g_infer_raw_bytes += raw.currentSize;
        }
    } else if (raw.status == RAW_ABORTED) {
        g_infer_raw_bytes = 0;
    }
}

// External frame inference endpoint: accepts raw JPEG in HTTP POST body from Webcam or Video!
static void handleInferFrame() {
    g_active_video_source = 2; // Mark external video/webcam active (pauses physical cam worker)

    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
    
    if (server.method() == HTTP_OPTIONS) {
        server.send(204);
        return;
    }

    if (server.hasArg("night_cam_ip")) {
        String new_ip = server.arg("night_cam_ip");
        new_ip.trim();
        if (new_ip.length() >= 7 && new_ip.length() <= 64) {
            g_night_cam_ip = new_ip;
            g_night_cam_connected = false;
            DUAL_PRINTF("[NIGHT-CAM] External ESP32-CAM IP updated to: %s\n", g_night_cam_ip.c_str());
        }
    }
    if (server.hasArg("vision_mode")) {
        String vm = server.arg("vision_mode");
        int target_mode = (vm == "night" || vm == "1") ? MODE_NIGHT_VISION : MODE_DAY_VISION;
        if (target_mode != g_active_vision_mode) {
            g_active_vision_mode = target_mode;
            if (g_inference_mutex && xSemaphoreTake(g_inference_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
                g_inference_engine.SwitchModel(target_mode);
                xSemaphoreGive(g_inference_mutex);
            }
            apply_camera_vision_mode(target_mode);
        }
    }

    int content_len = server.clientContentLength();
    int bytes_read = (int)g_infer_raw_bytes;

    // Fallback 1: If raw stream was not triggered, read directly from socket
    if (bytes_read == 0 && content_len > 0 && content_len <= (int)g_snapshot_buf_size) {
        WiFiClient client = server.client();
        uint32_t start_read = millis();
        while (bytes_read < content_len && client.connected() && (millis() - start_read < 2000)) {
            int avail = client.available();
            if (avail > 0) {
                int to_read = (avail < (content_len - bytes_read)) ? avail : (content_len - bytes_read);
                client.read(&g_upload_staging_buf[bytes_read], to_read);
                bytes_read += to_read;
            } else {
                delay(1);
            }
        }
    }

    // Fallback 2: Check server.arg("plain") in case WebServer buffered the POST payload
    if (bytes_read == 0 && server.hasArg("plain")) {
        String body = server.arg("plain");
        size_t blen = body.length();
        if (blen > 0 && blen <= g_snapshot_buf_size) {
            memcpy(g_upload_staging_buf, (const uint8_t*)body.c_str(), blen);
            bytes_read = (int)blen;
        }
    }
    g_infer_raw_bytes = 0; // Reset for subsequent requests

    if (bytes_read <= 0 || bytes_read > (int)g_snapshot_buf_size) {
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(400, "application/json", "{\"error\":\"Invalid frame length\"}");
        return;
    }

    // Mirror to snapshot buffer so the live web dashboard image updates with the webcam/video frame!
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(15)) == pdTRUE) {
        if (g_latest_jpg_buf && bytes_read <= (int)MAX_JPG_BUF_SIZE) {
            memcpy(g_latest_jpg_buf, g_upload_staging_buf, bytes_read);
            g_latest_jpg_len = bytes_read;
        }
        xSemaphoreGive(g_snapshot_mutex);
    }

    camera_fb_t upload_fb;
    upload_fb.buf    = g_upload_staging_buf;
    upload_fb.len    = bytes_read;
    upload_fb.width  = 128;
    upload_fb.height = 128;
    upload_fb.format = PIXFORMAT_JPEG;

    int8_t* tensor_input    = g_inference_engine.GetInputDataPtr();
    const float input_scale = g_inference_engine.GetInputScale();
    const int32_t input_zp  = g_inference_engine.GetInputZeroPoint();
    const int model_w       = g_inference_engine.GetInputWidth();
    const int model_h       = g_inference_engine.GetInputHeight();
    const int model_c       = g_inference_engine.GetInputChannels();

    int64_t t0 = esp_timer_get_time();
    bool preproc_ok = ImagePreprocessor::ResizeJPEGToQuantizedTensor(
        &upload_fb, tensor_input, model_w, model_h, input_scale, input_zp, model_c
    );

    if (!preproc_ok) {
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.send(500, "application/json", "{\"error\":\"JPEG decode failed\"}");
        return;
    }

    int64_t t1 = esp_timer_get_time();
    InferenceMetrics metrics;
    metrics.preprocess_time_ms = (uint32_t)((t1 - t0) / 1000);

    bool inf_ok = false;
    if (g_inference_mutex && xSemaphoreTake(g_inference_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        inf_ok = g_inference_engine.RunInference(metrics);
        xSemaphoreGive(g_inference_mutex);
    }
    int64_t t2 = esp_timer_get_time();
    metrics.inference_time_ms = (uint32_t)((t2 - t1) / 1000);
    metrics.total_pipeline_ms = (uint32_t)((t2 - t0) / 1000);

    // Update telemetry & physical hardware outputs
    g_latest_human_conf = metrics.human_confidence;
    g_latest_dog_conf   = metrics.dog_confidence;
    g_latest_tiger_conf = metrics.tiger_confidence;
    g_latest_bear_conf  = metrics.bear_confidence;
    g_latest_result     = metrics.result;

    g_latest_preproc_ms = metrics.preprocess_time_ms;
    g_latest_infer_ms   = metrics.inference_time_ms;
    g_latest_total_ms   = metrics.total_pipeline_ms;

    // Track peak confidences during 5-second environment scan (Webcam & Video sources)
    if (g_scan_active) {
        if (metrics.human_confidence > g_scan_peak_human_conf) g_scan_peak_human_conf = metrics.human_confidence;
        if (metrics.dog_confidence   > g_scan_peak_dog_conf)   g_scan_peak_dog_conf   = metrics.dog_confidence;
        if (metrics.tiger_confidence > g_scan_peak_tiger_conf) g_scan_peak_tiger_conf = metrics.tiger_confidence;
        if (metrics.bear_confidence  > g_scan_peak_bear_conf)  g_scan_peak_bear_conf  = metrics.bear_confidence;
    }

    bool is_detected = (metrics.result != DETECTION_NONE);
    digitalWrite(LED_PIN, is_detected ? HIGH : LOW);
#if defined(ALARM_BUZZER_PIN) && (ALARM_BUZZER_PIN >= 0)
    digitalWrite(ALARM_BUZZER_PIN, is_detected ? HIGH : LOW);
#endif

    bool queued_for_upload = false;
    // Network Alert Upload: ONLY when intentional scan is active & not yet pushed during this scan
    if (g_scan_active && !g_scan_alert_sent && is_detected && g_alert_queue) {
        uint32_t now_ms = millis();
        int res_idx = (int)metrics.result;
        if (res_idx >= 0 && res_idx < 6) {
            if ((now_ms - s_last_alert_time[res_idx]) >= ALERT_COOLDOWN_MS) {
                s_last_alert_time[res_idx] = now_ms;
                g_scan_alert_sent = true; // Send exactly one confirmed alert per scan session

                size_t snap_size = (size_t)bytes_read;
                if (snap_size > 0 && g_upload_staging_buf) {
                    uint8_t* alert_jpg = (uint8_t*)heap_caps_malloc(snap_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (!alert_jpg) {
                        alert_jpg = (uint8_t*)malloc(snap_size);
                    }
                    if (alert_jpg) {
                        memcpy(alert_jpg, g_upload_staging_buf, snap_size);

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
                        strncpy(alert_item.vision_mode, (g_active_vision_mode == MODE_DAY_VISION) ? "DAY" : "NIGHT", sizeof(alert_item.vision_mode) - 1);
                        alert_item.vision_mode[sizeof(alert_item.vision_mode) - 1] = '\0';
                        alert_item.timestamp_ms = now_ms;
                        alert_item.jpeg_buf = alert_jpg;
                        alert_item.jpeg_len = snap_size;

                        if (xQueueSend(g_alert_queue, &alert_item, 0) != pdTRUE) {
                            DUAL_PRINTLN("[UPLOADER] ⚠️ Alert queue full, dropping video frame.");
                            free(alert_jpg);
                        } else {
                            queued_for_upload = true;
                            DUAL_PRINTF("[UPLOADER] 📥 Queued UPLOADED VIDEO alert for %s (%.1f%%) for cloud upload.\n", lbl, conf * 100.0f);
                        }
                    }
                }
            }
        }
    }

    const char* res_str = "NONE";
    switch (metrics.result) {
        case DETECTION_HUMAN: res_str = "HUMAN_DETECTED"; break;
        case DETECTION_DOG:   res_str = "DOG_DETECTED";   break;
        case DETECTION_TIGER: res_str = "TIGER_DETECTED"; break;
        case DETECTION_BEAR:  res_str = "BEAR_DETECTED";  break;
        case DETECTION_MULTI: res_str = "MULTI_DETECTED"; break;
        default: break;
    }

    char resp[360];
    snprintf(resp, sizeof(resp),
        "{\"result\":\"%s\",\"result_id\":%d,\"human\":%.1f,\"dog\":%.1f,\"tiger\":%.1f,\"bear\":%.1f,\"preproc_ms\":%u,\"infer_ms\":%u,\"total_ms\":%u,\"uploaded\":%s}",
        res_str, (int)metrics.result,
        metrics.human_confidence * 100.0f,
        metrics.dog_confidence * 100.0f,
        metrics.tiger_confidence * 100.0f,
        metrics.bear_confidence * 100.0f,
        metrics.preprocess_time_ms,
        metrics.inference_time_ms,
        metrics.total_pipeline_ms,
        queued_for_upload ? "true" : "false"
    );
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", resp);
}

static void handleScan() {
    uint32_t dur = 5000;
    if (server.hasArg("duration")) {
        dur = server.arg("duration").toInt();
        if (dur < 1000) dur = 1000;
        if (dur > 30000) dur = 30000;
    }
    triggerScan(dur);
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", "{\"status\":\"scan_started\",\"duration_ms\":5000}");
}

// ==============================================================================
// CAMERA HARDWARE INITIALIZATION (CRISP & ULTRA-CLEAR HD TUNING)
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
    config.frame_size   = CAM_FRAME_SIZE;    // Default: FRAMESIZE_VGA (640x480) - 4x more clarity!
    config.jpeg_quality = 10;                // 10: High JPEG fidelity, crisp edges, minimal compression

    config.fb_count    = CAM_FB_COUNT;       // 2 framebuffers for continuous DMA ping-pong
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode   = CAMERA_GRAB_LATEST; // Always grab freshest frame to eliminate latency

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("[ERROR] Camera init failed: 0x%x\n", err);
        return err;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        // 1. Crystal-Clear Sharpness & Denoise DSP
        s->set_sharpness(s, 2);       // +2: Maximum hardware edge enhancement (tack-sharp details)
        s->set_denoise(s, 1);         // 1: Hardware spatial/temporal noise filter (cleans grain)
        s->set_quality(s, 10);        // 10: High-fidelity JPEG detail preservation

        // 2. High-Vibrancy Exposure & Color Fidelity
        s->set_brightness(s, 1);      // Bright indoor exposure
        s->set_contrast(s, 1);        // Clean crisp dynamic contrast
        s->set_saturation(s, 2);      // +2: Rich vibrant natural colors
        s->set_special_effect(s, 0);  // Normal color mode
        s->set_whitebal(s, 1);        // Enable Auto White Balance
        s->set_awb_gain(s, 1);        // Enable AWB Gain
        s->set_wb_mode(s, 0);         // Auto AWB mode
        s->set_exposure_ctrl(s, 1);   // Enable Auto Exposure
        s->set_aec2(s, 1);            // Enable Auto Exposure DSP
        s->set_ae_level(s, 1);        // Target exposure boost (+1)
        s->set_gain_ctrl(s, 1);       // Enable Auto Gain Control
        s->set_gainceiling(s, (gainceiling_t)GAINCEILING_4X);
        s->set_bpc(s, 1);             // Black Pixel Correction
        s->set_wpc(s, 1);             // White Pixel Correction
        s->set_raw_gma(s, 1);         // Gamma curve correction (clears dark crushed shadows)
        s->set_lenc(s, 1);            // Lens shading correction (clears dark vignetted corners)
        s->set_vflip(s, 1);           // Upright orientation
        s->set_hmirror(s, 0);
    }

    Serial.println("[OK] Camera initialized in Ultra-Clear VGA (640x480) with hardware sharpness.");
    return ESP_OK;
}

// ==============================================================================
// CORE 0: CAMERA STREAM & CAPTURE WORKER
// ==============================================================================
void cameraStreamTask(void* pvParameters) {
    uint32_t last_night_err_log = 0;
    bool night_cam_grayscale_configured = false;
    while (true) {
#if defined(ENABLE_EXTERNAL_NIGHT_CAM) && (ENABLE_EXTERNAL_NIGHT_CAM == true)
        if (g_active_vision_mode == MODE_NIGHT_VISION) {
            if (WiFi.status() == WL_CONNECTED && g_night_cam_ip.length() > 0 && g_night_cam_rx_buf) {
                if (!night_cam_grayscale_configured) {
                    HTTPClient cfgHttp;
                    cfgHttp.setReuse(false);
                    cfgHttp.setConnectTimeout(600);
                    cfgHttp.setTimeout(800);
                    String gsUrl = "http://" + g_night_cam_ip + "/control?var=special_effect&val=2";
                    if (cfgHttp.begin(gsUrl)) {
                        int cfgCode = cfgHttp.GET();
                        if (cfgCode == HTTP_CODE_OK) {
                            night_cam_grayscale_configured = true;
                            DUAL_PRINTLN("[NIGHT-CAM] External ESP-CAM switched to hardware Grayscale mode!");
                        }
                        cfgHttp.end();
                    }
                }
                HTTPClient http;
                http.setReuse(false);
                http.setConnectTimeout(800);
                http.setTimeout(1500);
                String url = "http://" + g_night_cam_ip + NIGHT_CAM_CAPTURE_PATH;
                if (http.begin(url)) {
                    int code = http.GET();
                    if (code == HTTP_CODE_OK) {
                        int content_len = http.getSize(); // May be -1 if chunked/unknown
                        WiFiClient* stream = http.getStreamPtr();
                        int bytes_read = 0;
                        uint32_t t_start = millis();
                        int max_cap = (int)((MAX_JPG_BUF_SIZE < g_snapshot_buf_size) ? MAX_JPG_BUF_SIZE : g_snapshot_buf_size);

                        while (bytes_read < max_cap && (millis() - t_start < 1500)) {
                            if (content_len > 0 && bytes_read >= content_len) break;
                            size_t avail = stream->available();
                            if (avail > 0) {
                                int remaining = (content_len > 0) ? (content_len - bytes_read) : (max_cap - bytes_read);
                                size_t to_read = (avail < (size_t)remaining) ? avail : (size_t)remaining;
                                int r = stream->readBytes(&g_night_cam_rx_buf[bytes_read], to_read);
                                if (r > 0) bytes_read += r;
                            } else {
                                if (!http.connected()) break;
                                vTaskDelay(pdMS_TO_TICKS(2));
                            }
                        }

                        bool valid_jpg = (bytes_read > 100 && g_night_cam_rx_buf[0] == 0xFF && g_night_cam_rx_buf[1] == 0xD8);
                        if (valid_jpg) {
                            if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                                memcpy(g_snapshot_psram_buf, g_night_cam_rx_buf, bytes_read);
                                g_snapshot_fb_meta.buf    = g_snapshot_psram_buf;
                                g_snapshot_fb_meta.len    = bytes_read;
                                g_snapshot_fb_meta.width  = 640;
                                g_snapshot_fb_meta.height = 480;
                                g_snapshot_fb_meta.format = PIXFORMAT_JPEG;

                                if (g_latest_jpg_buf) {
                                    memcpy(g_latest_jpg_buf, g_night_cam_rx_buf, bytes_read);
                                    g_latest_jpg_len = bytes_read;
                                }
                                xSemaphoreGive(g_snapshot_mutex);
                            }
                            g_night_cam_connected = true;
                        } else {
                            g_night_cam_connected = false;
                        }
                    } else {
                        g_night_cam_connected = false;
                        if (millis() - last_night_err_log > 3000) {
                            last_night_err_log = millis();
                            DUAL_PRINTF("[NIGHT-CAM] Fetch failed (HTTP %d) -> %s\n", code, url.c_str());
                        }
                    }
                    http.end();
                } else {
                    g_night_cam_connected = false;
                }
            } else {
                g_night_cam_connected = false;
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
#endif
        g_night_cam_connected = false;
        night_cam_grayscale_configured = false;
        if (!g_local_cam_ok) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        // Fast copy into PSRAM buffers under mutex held for ONLY 0.02ms
        if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (g_snapshot_psram_buf && g_snapshot_buf_size >= fb->len) {
                memcpy(g_snapshot_psram_buf, fb->buf, fb->len);
                g_snapshot_fb_meta.buf    = g_snapshot_psram_buf;
                g_snapshot_fb_meta.len    = fb->len;
                g_snapshot_fb_meta.width  = fb->width;
                g_snapshot_fb_meta.height = fb->height;
                g_snapshot_fb_meta.format = fb->format;
            }
            if (g_latest_jpg_buf && fb->len <= MAX_JPG_BUF_SIZE) {
                memcpy(g_latest_jpg_buf, fb->buf, fb->len);
                g_latest_jpg_len = fb->len;
            }
            xSemaphoreGive(g_snapshot_mutex);
        }

        esp_camera_fb_return(fb);
        vTaskDelay(pdMS_TO_TICKS(15)); // Smooth ~25-30 FPS streaming
    }
}

// ==============================================================================
// CORE 1: EDGE-AI INFERENCE WORKER (DECOUPLED & 5-SEC SCAN ENABLED)
// ==============================================================================
void inferenceWorkerTask(void* pvParameters) {
    int8_t* tensor_input    = g_inference_engine.GetInputDataPtr();
    const float input_scale = g_inference_engine.GetInputScale();
    const int32_t input_zp  = g_inference_engine.GetInputZeroPoint();
    const int model_w       = g_inference_engine.GetInputWidth();
    const int model_h       = g_inference_engine.GetInputHeight();
    const int model_c       = g_inference_engine.GetInputChannels();

    vTaskDelay(pdMS_TO_TICKS(800)); // Allow camera to produce first stable frames

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(INFERENCE_INTERVAL_MS));

        // Manage 5-second on-demand scan timeout
        if (g_scan_active && !g_continuous_mode) {
            uint32_t elapsed = millis() - g_scan_start_millis;
            if (elapsed >= g_scan_duration_ms) {
                g_scan_active = false;
                g_scan_completed = true;
                const float thresh = g_confidence_threshold_user;
                const bool h = (g_scan_peak_human_conf >= thresh && g_scan_hits_human >= 1);
                const bool d = (g_scan_peak_dog_conf   >= thresh && g_scan_hits_dog   >= 1);
                const bool t = (g_scan_peak_tiger_conf >= thresh && g_scan_hits_tiger >= 1);
                const bool b = (g_scan_peak_bear_conf  >= thresh && g_scan_hits_bear  >= 1);
                int count = (h ? 1 : 0) + (d ? 1 : 0) + (t ? 1 : 0) + (b ? 1 : 0);
                if (count > 1) {
                    g_latest_result = DETECTION_MULTI;
                } else if (t) {
                    g_latest_result = DETECTION_TIGER;
                } else if (b) {
                    g_latest_result = DETECTION_BEAR;
                } else if (h) {
                    g_latest_result = DETECTION_HUMAN;
                } else if (d) {
                    g_latest_result = DETECTION_DOG;
                } else {
                    g_latest_result = DETECTION_NONE;
                }
                DUAL_PRINTF("[SCAN] >>> Scan Complete! Peak Human: %.1f%%, Dog: %.1f%%, Tiger: %.1f%%, Bear: %.1f%% -> Result: %d <<<\n",
                    g_scan_peak_human_conf * 100.0f,
                    g_scan_peak_dog_conf * 100.0f,
                    g_scan_peak_tiger_conf * 100.0f,
                    g_scan_peak_bear_conf * 100.0f,
                    g_latest_result);
            }
        }

        // If in on-demand mode and not currently scanning, sleep lightly to conserve CPU/power
        if (!g_continuous_mode && !g_scan_active) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        // If user is currently running external video or webcam, DO NOT run camera inference or queue cam alerts!
        if (g_active_video_source != 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        size_t frame_len = 0;
        // Take mutex for ONLY ~0.02ms to stage snapshot into inference buffer
        if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(30)) == pdTRUE) {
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

        // All preprocessing and inference run on the private buffer with ZERO LOCKS!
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

        bool inf_ok = false;
        if (g_inference_mutex && xSemaphoreTake(g_inference_mutex, pdMS_TO_TICKS(150)) == pdTRUE) {
            inf_ok = g_inference_engine.RunInference(metrics);
            xSemaphoreGive(g_inference_mutex);
        }
        int64_t pipeline_end = esp_timer_get_time();
        metrics.total_pipeline_ms = (uint32_t)((pipeline_end - pipeline_start) / 1000);

        if (!inf_ok) {
            continue;
        }

        // Track peak confidences and multi-frame confirmation hits during the 5-second scan window
        const float thresh = g_confidence_threshold_user;
        if (g_scan_active) {
            if (metrics.human_confidence > g_scan_peak_human_conf) {
                g_scan_peak_human_conf = metrics.human_confidence;
            }
            if (metrics.dog_confidence > g_scan_peak_dog_conf) {
                g_scan_peak_dog_conf = metrics.dog_confidence;
            }
            if (metrics.tiger_confidence > g_scan_peak_tiger_conf) {
                g_scan_peak_tiger_conf = metrics.tiger_confidence;
            }
            if (metrics.bear_confidence > g_scan_peak_bear_conf) {
                g_scan_peak_bear_conf = metrics.bear_confidence;
            }
            if (metrics.human_confidence >= thresh) g_scan_hits_human++;
            if (metrics.dog_confidence   >= thresh) g_scan_hits_dog++;
            if (metrics.tiger_confidence >= thresh) g_scan_hits_tiger++;
            if (metrics.bear_confidence  >= thresh) g_scan_hits_bear++;
        }

        // Evaluate detection state against user confidence threshold
        const bool h = (metrics.human_confidence >= thresh);
        const bool d = (metrics.dog_confidence >= thresh);
        const bool t = (metrics.tiger_confidence >= thresh);
        const bool b = (metrics.bear_confidence >= thresh);

        int count = (h ? 1 : 0) + (d ? 1 : 0) + (t ? 1 : 0) + (b ? 1 : 0);
        if (count > 1) {
            metrics.result = DETECTION_MULTI;
        } else if (t) {
            metrics.result = DETECTION_TIGER;
        } else if (b) {
            metrics.result = DETECTION_BEAR;
        } else if (h) {
            metrics.result = DETECTION_HUMAN;
        } else if (d) {
            metrics.result = DETECTION_DOG;
        } else {
            metrics.result = DETECTION_NONE;
        }
        g_latest_result = metrics.result;

        // Atomic telemetry update for Web Dashboard
        g_latest_human_conf = metrics.human_confidence;
        g_latest_dog_conf   = metrics.dog_confidence;
        g_latest_tiger_conf = metrics.tiger_confidence;
        g_latest_bear_conf  = metrics.bear_confidence;
        g_latest_preproc_ms = metrics.preprocess_time_ms;
        g_latest_infer_ms   = metrics.inference_time_ms;
        g_latest_total_ms   = metrics.total_pipeline_ms;

        // Physical Standalone Hardware Alerts (LED and optional Buzzer)
        bool is_detected = (metrics.result != DETECTION_NONE);
        digitalWrite(LED_PIN, is_detected ? HIGH : LOW);
#if defined(ALARM_BUZZER_PIN) && (ALARM_BUZZER_PIN >= 0)
        digitalWrite(ALARM_BUZZER_PIN, is_detected ? HIGH : LOW);
#endif

        // Dual logging on state change
        static int last_logged_res = -1;
        if (metrics.result != last_logged_res) {
            last_logged_res = metrics.result;
            if (metrics.result == DETECTION_HUMAN) {
                DUAL_PRINTF("[STANDALONE-ALERT] 👤 HUMAN DETECTED! (Conf: %.1f%% | Infer: %ums)\n", 
                    metrics.human_confidence * 100.0f, metrics.inference_time_ms);
            } else if (metrics.result == DETECTION_DOG) {
                DUAL_PRINTF("[STANDALONE-ALERT] 🐕 DOG DETECTED! (Conf: %.1f%% | Infer: %ums)\n", 
                    metrics.dog_confidence * 100.0f, metrics.inference_time_ms);
            } else if (metrics.result == DETECTION_TIGER) {
                DUAL_PRINTF("[STANDALONE-ALERT] 🐅 TIGER DETECTED! (Conf: %.1f%% | Infer: %ums)\n", 
                    metrics.tiger_confidence * 100.0f, metrics.inference_time_ms);
            } else if (metrics.result == DETECTION_BEAR) {
                DUAL_PRINTF("[STANDALONE-ALERT] 🐻 BEAR DETECTED! (Conf: %.1f%% | Infer: %ums)\n", 
                    metrics.bear_confidence * 100.0f, metrics.inference_time_ms);
            } else if (metrics.result == DETECTION_MULTI) {
                DUAL_PRINTF("[STANDALONE-ALERT] ⚠️ MULTIPLE TARGETS DETECTED! (Infer: %ums)\n", metrics.inference_time_ms);
            } else if (metrics.result == DETECTION_NONE) {
                DUAL_PRINTLN("[STANDALONE-STATUS] Environment Clear");
            }
        }

        // Decoupled Background Network Alert Upload: ONLY when intentional scan is active & not yet pushed during this scan
        if (g_scan_active && !g_scan_alert_sent && is_detected && g_alert_queue) {
            uint32_t now_ms = millis();
            int res_idx = (int)metrics.result;
            if (res_idx >= 0 && res_idx < 6) {
                if ((now_ms - s_last_alert_time[res_idx]) >= ALERT_COOLDOWN_MS) {
                    s_last_alert_time[res_idx] = now_ms;
                    g_scan_alert_sent = true; // Send exactly one confirmed alert per scan session

                    size_t snap_size = g_infer_fb_meta.len;
                    if (snap_size > 0 && g_infer_fb_meta.buf) {
                        uint8_t* alert_jpg = (uint8_t*)heap_caps_malloc(snap_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (!alert_jpg) {
                            alert_jpg = (uint8_t*)malloc(snap_size);
                        }
                        if (alert_jpg) {
                            memcpy(alert_jpg, g_infer_fb_meta.buf, snap_size);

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
                            strncpy(alert_item.vision_mode, (g_active_vision_mode == MODE_DAY_VISION) ? "DAY" : "NIGHT", sizeof(alert_item.vision_mode) - 1);
                            alert_item.vision_mode[sizeof(alert_item.vision_mode) - 1] = '\0';
                            alert_item.timestamp_ms = now_ms;
                            alert_item.jpeg_buf = alert_jpg;
                            alert_item.jpeg_len = snap_size;

                            if (xQueueSend(g_alert_queue, &alert_item, 0) != pdTRUE) {
                                DUAL_PRINTLN("[UPLOADER] ⚠️ Alert queue full, dropping frame.");
                                free(alert_jpg);
                            } else {
                                DUAL_PRINTF("[UPLOADER] 📥 Queued alert for %s (%.1f%%) for cloud upload.\n", lbl, conf * 100.0f);
                            }
                        }
                    }
                }
            }
        }
    }
}

// ==============================================================================
// ASYNCHRONOUS BACKEND CLOUD / SERVER ALERT UPLOADER TASK (CORE 0)
// ==============================================================================
static bool parseBackendUrl(const String& url, String& host, uint16_t& port, String& path) {
    int start = url.indexOf("://");
    start = (start == -1) ? 0 : start + 3;
    int pathStart = url.indexOf('/', start);
    String hostPort = (pathStart == -1) ? url.substring(start) : url.substring(start, pathStart);
    path = (pathStart == -1) ? "/" : url.substring(pathStart);
    int colon = hostPort.indexOf(':');
    if (colon != -1) {
        host = hostPort.substring(0, colon);
        port = (uint16_t)hostPort.substring(colon + 1).toInt();
    } else {
        host = hostPort;
        port = url.startsWith("https") ? 443 : 80;
    }
    return (host.length() > 0);
}

static bool discoverBackendServer(String& host, uint16_t& port) {
    WiFiUDP udp;
    if (!udp.begin(0)) return false;

    DUAL_PRINTLN("[DISCOVERY] Probing local Wi-Fi for VisionGuard Server (UDP 5001)...");
    const char* probe = "VISIONGUARD_DISCOVER";
    IPAddress bcast(255, 255, 255, 255);
    udp.beginPacket(bcast, 5001);
    udp.write((const uint8_t*)probe, strlen(probe));
    udp.endPacket();

    // Also send subnet directed broadcast (e.g. 192.168.x.255) for routers that drop 255.255.255.255
    IPAddress ip = WiFi.localIP();
    IPAddress mask = WiFi.subnetMask();
    IPAddress subnetBcast(
        ip[0] | (~mask[0]),
        ip[1] | (~mask[1]),
        ip[2] | (~mask[2]),
        ip[3] | (~mask[3])
    );
    udp.beginPacket(subnetBcast, 5001);
    udp.write((const uint8_t*)probe, strlen(probe));
    udp.endPacket();

    uint32_t start = millis();
    while (millis() - start < 900) {
        int pktSize = udp.parsePacket();
        if (pktSize > 0) {
            char buf[64];
            int len = udp.read(buf, sizeof(buf) - 1);
            if (len > 0) {
                buf[len] = '\0';
                String msg(buf);
                msg.trim();
                if (msg.startsWith("VISIONGUARD_HERE:")) {
                    uint16_t p = (uint16_t)msg.substring(17).toInt();
                    if (p > 0) {
                        host = udp.remoteIP().toString();
                        port = p;
                        udp.stop();
                        DUAL_PRINTF("[DISCOVERY] ✅ Auto-discovered VisionGuard Server at %s:%d\n", host.c_str(), port);
                        return true;
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    udp.stop();
    return false;
}

void alert_uploader_task(void* pvParameters) {
    // Real PC Wi-Fi IP or Cloud HTTPS URL
    String serverHost = "192.168.31.31";
    uint16_t serverPort = 5000;
    String serverPath = "/api/v1/alerts";
    bool isHttps = String(BACKEND_SERVER_URL).startsWith("https://");

    parseBackendUrl(BACKEND_SERVER_URL, serverHost, serverPort, serverPath);

    DUAL_PRINTLN("--------------------------------------------------------");
    DUAL_PRINTF("[UPLOADER] 🚀 Live Alert Uploader Ready -> %s://%s:%d%s\n", 
                isHttps ? "https" : "http", serverHost.c_str(), serverPort, serverPath.c_str());
    DUAL_PRINTLN("--------------------------------------------------------");

    AlertPayload alert;
    while (true) {
        if (xQueueReceive(g_alert_queue, &alert, portMAX_DELAY) == pdTRUE) {
            if (WiFi.status() != WL_CONNECTED) {
                DUAL_PRINTF("[UPLOADER] ⚠️ Wi-Fi not connected. Dropping alert for %s\n", alert.label);
                if (alert.jpeg_buf) {
                    free(alert.jpeg_buf);
                    alert.jpeg_buf = nullptr;
                }
                continue;
            }

            DUAL_PRINTF("[UPLOADER] 📤 Uploading %s (%.1f%%) snapshot (%u bytes) to %s:%d%s...\n", 
                        alert.label, alert.confidence * 100.0f, (unsigned int)alert.jpeg_len,
                        serverHost.c_str(), serverPort, serverPath.c_str());

            WiFiClient plainClient;
            WiFiClientSecure secureClient;
            WiFiClient* clientPtr = &plainClient;
            if (isHttps) {
                secureClient.setInsecure();
                clientPtr = &secureClient;
            }
            clientPtr->setTimeout(8000);

            bool connected = clientPtr->connect(serverHost.c_str(), serverPort);
            if (!connected && !isHttps) {
                if (discoverBackendServer(serverHost, serverPort)) {
                    connected = clientPtr->connect(serverHost.c_str(), serverPort);
                }
            }

            if (connected) {
                String boundary = "----ESP32Boundary" + String(millis());
                String contentType = "multipart/form-data; boundary=" + boundary;

                String part1 = "--" + boundary + "\r\n";
                part1 += "Content-Disposition: form-data; name=\"metadata\"\r\n";
                part1 += "Content-Type: application/json\r\n\r\n";
                part1 += "{\"device_id\":\"" + String(alert.device_id) + "\",";
                part1 += "\"label\":\"" + String(alert.label) + "\",";
                part1 += "\"confidence\":" + String(alert.confidence, 2) + ",";
                part1 += "\"vision_mode\":\"" + String(alert.vision_mode) + "\"}\r\n";

                String part2_hdr = "--" + boundary + "\r\n";
                part2_hdr += "Content-Disposition: form-data; name=\"snapshot\"; filename=\"snapshot.jpg\"\r\n";
                part2_hdr += "Content-Type: image/jpeg\r\n\r\n";

                String footer = "\r\n--" + boundary + "--\r\n";

                size_t total_length = part1.length() + part2_hdr.length() + alert.jpeg_len + footer.length();

                clientPtr->print("POST " + serverPath + " HTTP/1.1\r\n");
                clientPtr->print("Host: " + serverHost + ((isHttps && serverPort == 443) ? "" : (":" + String(serverPort))) + "\r\n");
                clientPtr->print("Content-Type: " + contentType + "\r\n");
                clientPtr->print("Content-Length: " + String(total_length) + "\r\n");
                clientPtr->print("Connection: close\r\n\r\n");

                clientPtr->print(part1);
                clientPtr->print(part2_hdr);
                if (alert.jpeg_buf && alert.jpeg_len > 0) {
                    clientPtr->write(alert.jpeg_buf, alert.jpeg_len);
                }
                clientPtr->print(footer);

                unsigned long timeout = millis();
                while (clientPtr->available() == 0) {
                    if (millis() - timeout > 6000) {
                        DUAL_PRINTLN("[UPLOADER] ⚠️ Server response timeout");
                        break;
                    }
                    delay(10);
                }

                if (clientPtr->available()) {
                    String statusLine = clientPtr->readStringUntil('\n');
                    DUAL_PRINTF("[UPLOADER] >>> [SUCCESS] %s detection uploaded! Server: %s\n", 
                                alert.label, statusLine.c_str());
                }
                clientPtr->stop();
            } else {
                DUAL_PRINTF("[UPLOADER] ❌ Failed to connect to server (%s:%d)\n", 
                            serverHost.c_str(), serverPort);
            }

            if (alert.jpeg_buf) {
                free(alert.jpeg_buf);
                alert.jpeg_buf = nullptr;
            }
        }
    }
}

// ==============================================================================
// MAIN FIRMWARE SETUP
// ==============================================================================
void setup() {
    Serial.begin(115200);
    Serial0.begin(115200);
    delay(500);

    // Initialize physical alert outputs
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);
#if defined(ALARM_BUZZER_PIN) && (ALARM_BUZZER_PIN >= 0)
    pinMode(ALARM_BUZZER_PIN, OUTPUT);
    digitalWrite(ALARM_BUZZER_PIN, LOW);
#endif
#if defined(IR_ILLUMINATOR_PIN) && (IR_ILLUMINATOR_PIN >= 0)
    pinMode(IR_ILLUMINATOR_PIN, OUTPUT);
    digitalWrite(IR_ILLUMINATOR_PIN, (g_active_vision_mode == MODE_NIGHT_VISION) ? HIGH : LOW);
#endif

    // Physical BOOT Button (GPIO 0, active LOW with internal pullup)
    pinMode(0, INPUT_PULLUP);
#if defined(LDR_SENSOR_PIN) && (LDR_SENSOR_PIN >= 0)
    pinMode(LDR_SENSOR_PIN, INPUT);
    analogReadResolution(12);
    analogSetPinAttenuation(LDR_SENSOR_PIN, ADC_11db);
#endif
    parseBackendUrl(BACKEND_SERVER_URL, g_backend_host, g_backend_port, g_backend_alerts_path);
    g_backend_is_https = String(BACKEND_SERVER_URL).startsWith("https://");

    DUAL_PRINTLN("");
    DUAL_PRINTLN("========================================================");
    DUAL_PRINTLN("🛡️  ESP32-S3 ULTRA-CLEAR VISION GUARD (VWW MOBILENET INT8)");
    DUAL_PRINTLN("   Resolution: VGA 640x480 (4x higher clarity than QVGA)");
    DUAL_PRINTLN("   Clarity: Hardware Sharpness +2, Spatial Noise Filter, Quality 10");
    DUAL_PRINTLN("   Hardware: ESP32-S3 N16R8 (16MB Flash, 8MB Octal PSRAM)");
    DUAL_PRINTLN("   Features: 5-Second Scan on Button/'R', Vivid Color Tuning");
    DUAL_PRINTLN("========================================================");

    // 1. Verify and initialize PSRAM
    if (psramInit()) {
        DUAL_PRINTF("[OK] Octal PSRAM initialized! Free: %u KB\n", (unsigned int)(ESP.getFreePsram() / 1024));
    } else {
        DUAL_PRINTLN("[FATAL] PSRAM init failed! Check OPI PSRAM board configuration.");
        while (1) delay(1000);
    }

    // 2. Initialize Mutexes and Inter-Core Snapshot Buffers in Octal PSRAM (256KB & 192KB for VGA/SVGA/HD)
    g_snapshot_mutex  = xSemaphoreCreateMutex();
    g_inference_mutex = xSemaphoreCreateMutex();
    g_snapshot_buf_size = 256 * 1024; // 256KB buffer for camera DMA frame
    g_snapshot_psram_buf = (uint8_t*)heap_caps_malloc(g_snapshot_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_latest_jpg_buf     = (uint8_t*)heap_caps_malloc(MAX_JPG_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_http_jpg_buf       = (uint8_t*)heap_caps_malloc(MAX_JPG_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_infer_staging_buf  = (uint8_t*)heap_caps_malloc(g_snapshot_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_upload_staging_buf = (uint8_t*)heap_caps_malloc(g_snapshot_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_night_cam_rx_buf   = (uint8_t*)heap_caps_malloc(MAX_JPG_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!g_snapshot_psram_buf || !g_latest_jpg_buf || !g_http_jpg_buf || !g_infer_staging_buf || !g_upload_staging_buf || !g_night_cam_rx_buf) {
        DUAL_PRINTLN("[FATAL] Failed to allocate staging buffers in PSRAM!");
        while (1) delay(1000);
    }

    // 3. Initialize DVP Camera with high-vibrancy color and exposure tuning
    esp_err_t cam_err = init_camera();
    bool cam_ok = (cam_err == ESP_OK);
    g_local_cam_ok = cam_ok;
    if (!cam_ok) {
        DUAL_PRINTLN("[WARN] DVP Hardware Camera not detected (damaged or detached).");
        DUAL_PRINTLN("[INFO] Ready for PC Webcam & Video Upload mode via /infer_frame!");
    } else {
        apply_camera_vision_mode(g_active_vision_mode);
    }

    // 4. Initialize TensorFlow Lite Micro Inference Engine (Day or Night)
    DUAL_PRINTF("[INFO] Free PSRAM before AI Engine Init: %u KB\n", (unsigned int)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    if (!g_inference_engine.Init(g_active_vision_mode)) {
        while (1) {
            DUAL_PRINTF("[FATAL] Inference Engine init failed! Free PSRAM: %u KB. Check arena size & operators.\n",
                        (unsigned int)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            delay(2000);
        }
    }

    // 5. Pin Tasks to Cores
    if (cam_ok || ENABLE_EXTERNAL_NIGHT_CAM) {
        xTaskCreatePinnedToCore(cameraStreamTask, "cam_task", STREAM_TASK_STACK_SIZE, NULL, CAMERA_TASK_PRIO, NULL, 0);
    }
    xTaskCreatePinnedToCore(inferenceWorkerTask, "ai_task", INFERENCE_TASK_STACK_SIZE, NULL, INFERENCE_TASK_PRIO, NULL, 1);

    // Initialize Alert Queue and start Asynchronous Cloud/Server Uploader on Core 0
    g_alert_queue = xQueueCreate(ALERT_QUEUE_SIZE, sizeof(AlertPayload));
    xTaskCreatePinnedToCore(alert_uploader_task, "alert_uploader", ALERT_TASK_STACK_SIZE, NULL, ALERT_TASK_PRIO, NULL, 0);

    // 6. Initialize Wi-Fi & Web Dashboard (load saved NVS Wi-Fi if available)
    if (ENABLE_WIFI) {
        g_wifi_prefs.begin("vg_wifi", true);
        String savedSsid = g_wifi_prefs.getString("ssid", "");
        String savedPass = g_wifi_prefs.getString("pass", "");
        g_wifi_prefs.end();
        if (savedSsid.length() > 0) {
            g_wifi_ssid = savedSsid;
            g_wifi_pass = savedPass;
            DUAL_PRINTF("[WIFI] Loaded saved Wi-Fi from NVS: '%s'\n", g_wifi_ssid.c_str());
        }

        WiFi.persistent(true);
        WiFi.setAutoReconnect(true);

        bool sta_connected = false;
        if (g_wifi_ssid.length() > 0) {
            WiFi.mode(WIFI_AP_STA);
            WiFi.setHostname("esp32-cam");
            WiFi.setSleep(false); // Disable modem sleep to prevent packet drops and timeouts

#if defined(USE_STATIC_IP) && (USE_STATIC_IP == true)
            IPAddress staticIP(STATIC_IP);
            IPAddress gateway(STATIC_GATEWAY);
            IPAddress subnet(STATIC_SUBNET);
            IPAddress dns(STATIC_DNS);
            WiFi.config(staticIP, gateway, subnet, dns);
            DUAL_PRINTF("[WIFI] Static IP configured: %s\n", staticIP.toString().c_str());
#endif

            DUAL_PRINTF("[WIFI] Connecting to '%s' ...\n", g_wifi_ssid.c_str());
            WiFi.begin(g_wifi_ssid.c_str(), g_wifi_pass.c_str());
            unsigned long start_attempt = millis();
            while (WiFi.status() != WL_CONNECTED && (millis() - start_attempt < WIFI_CONNECT_TIMEOUT_MS)) {
                delay(300);
                DUAL_PRINT(".");
            }
            DUAL_PRINTLN("");
            if (WiFi.status() == WL_CONNECTED) {
                sta_connected = true;
                WiFi.setSleep(false); // Re-assert sleep off once connected
            } else {
                DUAL_PRINTLN("[WIFI] Router connection timed out. Running in SoftAP Hotspot mode...");
            }
            WiFi.softAP(AP_SSID, AP_PASSWORD);
            DUAL_PRINTF("[WIFI] SoftAP Hotspot Active: SSID='%s' | IP=%s (Night-CAM connects here)\n",
                        AP_SSID, WiFi.softAPIP().toString().c_str());
        } else {
            WiFi.mode(WIFI_AP);
            WiFi.softAP(AP_SSID, AP_PASSWORD);
        }

        if (MDNS.begin("esp32-cam")) {
            MDNS.addService("http", "tcp", 80);
        }

        // Web Server Routes
        server.enableCORS(true);
        server.on("/", HTTP_GET, handleRoot);
        server.on("/status", HTTP_GET, handleStatus);
        server.on("/snapshot", HTTP_GET, handleSnapshot);
        server.on("/stream", HTTP_GET, handleStream);
        server.on("/control", HTTP_GET, handleControl);
        server.on("/scan", HTTP_GET, handleScan);
        server.on("/wifi", HTTP_GET, []() {
            String s = server.hasArg("ssid") ? server.arg("ssid") : "";
            String p = server.hasArg("pass") ? server.arg("pass") : "";
            s.trim();
            if (s.length() == 0) {
                server.send(400, "application/json", "{\"error\":\"Missing ssid parameter\"}");
                return;
            }
            server.send(200, "application/json", "{\"status\":\"connecting\",\"ssid\":\"" + s + "\"}");
            delay(200);
            applyNewWifiCredentials(s, p);
        });
        server.on("/infer_frame", HTTP_POST, handleInferFrame, handleInferRaw);
        server.on("/infer_frame", HTTP_OPTIONS, []() {
            server.sendHeader("Access-Control-Allow-Origin", "*");
            server.sendHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
            server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
            server.send(204);
        });
        server.onNotFound([]() {
            DUAL_PRINTF("[HTTP] 404 Route requested: %s\n", server.uri().c_str());
            server.send(404, "text/plain", "Not Found");
        });
        server.begin();

        DUAL_PRINTLN("\n========================================================");
        DUAL_PRINTLN("🚀 ESP32-S3 ULTRA-CLEAR VISION WEB DASHBOARD READY!");
        if (sta_connected) {
            DUAL_PRINTF("   👉 Local Wi-Fi URL:   http://%s\n", WiFi.localIP().toString().c_str());
            DUAL_PRINTLN("   👉 Hostname mDNS URL: http://esp32-cam.local");
        } else {
            IPAddress apIP = WiFi.softAPIP();
            DUAL_PRINTF("   👉 Direct AP Hotspot: http://%s\n", apIP.toString().c_str());
            DUAL_PRINTF("      (SSID: '%s' | Password: '%s')\n", AP_SSID, AP_PASSWORD);
        }
        DUAL_PRINTLN("   💡 TIP: Press 'R' on keyboard or physical BOOT button (GPIO 0) to scan!");
        DUAL_PRINTLN("========================================================\n");
    } else {
        DUAL_PRINTLN("[WIFI] Wi-Fi disabled in app_config.h.");
    }

    DUAL_PRINTLN("[OK] System initialized. Ready for on-demand environment scanning.");
}

static void applyVisionModeImmediate(int target_mode) {
    if (target_mode == g_active_vision_mode) return;
    g_active_vision_mode = target_mode;
    if (g_inference_mutex && xSemaphoreTake(g_inference_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        g_inference_engine.SwitchModel(target_mode);
        xSemaphoreGive(g_inference_mutex);
    }
    apply_camera_vision_mode(target_mode);
    DUAL_PRINTF("[MODE-SWITCH] Switched to %s (Mode: %s)\n",
                (target_mode == MODE_NIGHT_VISION) ? "NIGHT-VISION" : "DAY-VISION",
                g_switch_mode.c_str());
}

static String extractJsonString(const String& json, const String& key) {
    String pat = "\"" + key + "\":";
    int idx = json.indexOf(pat);
    if (idx == -1) return "";
    int start = idx + pat.length();
    while (start < (int)json.length() && json[start] == ' ') start++;
    if (start >= (int)json.length() || json[start] != '"') return "";
    start++;
    int end = json.indexOf('"', start);
    if (end == -1) return "";
    return json.substring(start, end);
}

static String extractJsonValue(const String& json, const String& key) {
    String pat = "\"" + key + "\":";
    int idx = json.indexOf(pat);
    if (idx == -1) return "";
    int start = idx + pat.length();
    while (start < (int)json.length() && (json[start] == ' ' || json[start] == '"')) start++;
    int end = start;
    while (end < (int)json.length() && json[end] != ',' && json[end] != '}' && json[end] != '"') end++;
    String val = json.substring(start, end);
    val.trim();
    return val;
}

static int hhmmToMinutes(const String& hhmm) {
    if (hhmm.length() < 5 || hhmm.charAt(2) != ':') return -1;
    int hh = hhmm.substring(0, 2).toInt();
    int mm = hhmm.substring(3, 5).toInt();
    return hh * 60 + mm;
}

static bool isTimeInNightWindow(const String& now_hhmm, const String& start_hhmm, const String& end_hhmm) {
    int now_m = hhmmToMinutes(now_hhmm);
    int start_m = hhmmToMinutes(start_hhmm);
    int end_m = hhmmToMinutes(end_hhmm);
    if (now_m < 0 || start_m < 0 || end_m < 0) return false;
    if (start_m <= end_m) {
        return (now_m >= start_m && now_m < end_m);
    }
    return (now_m >= start_m || now_m < end_m);
}

static void syncRemoteDeviceConfig() {
    if (WiFi.status() != WL_CONNECTED || g_backend_host.length() == 0) return;

    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(1500);
    http.setTimeout(2500);
    String url = String(g_backend_is_https ? "https://" : "http://") + g_backend_host +
                 ((g_backend_is_https && g_backend_port == 443) ? "" : (":" + String(g_backend_port))) +
                 "/api/v1/device/config?device_id=" + String(DEVICE_ID);
    url.replace(" ", "%20");

    WiFiClientSecure secClient;
    bool began = false;
    if (g_backend_is_https) {
        secClient.setInsecure();
        began = http.begin(secClient, url);
    } else {
        began = http.begin(url);
    }
    if (!began) return;

    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        http.end();
        if (!g_backend_is_https) {
            discoverBackendServer(g_backend_host, g_backend_port);
        }
        return;
    }

    String payload = http.getString();
    http.end();

    String mode = extractJsonString(payload, "switch_mode");
    String manualVis = extractJsonString(payload, "manual_vision");
    String nightStart = extractJsonString(payload, "night_start");
    String nightEnd = extractJsonString(payload, "night_end");
    String nightIp = extractJsonString(payload, "night_cam_ip");
    String serverTime = extractJsonString(payload, "server_time_hhmm");
    String newWifiSsid = extractJsonString(payload, "wifi_ssid");
    String newWifiPass = extractJsonString(payload, "wifi_password");
    String ldrStr = extractJsonValue(payload, "ldr_dark_high");
    String ldrSamplesStr = extractJsonValue(payload, "ldr_samples");
    String ldrThreshStr = extractJsonValue(payload, "ldr_threshold");
    String threshStr = extractJsonValue(payload, "threshold");
    int ver = extractJsonValue(payload, "version").toInt();

    if (mode.length() > 0) g_switch_mode = mode;
    if (manualVis.length() > 0) g_manual_vision = manualVis;
    if (nightStart.length() == 5) g_night_start_hhmm = nightStart;
    if (nightEnd.length() == 5) g_night_end_hhmm = nightEnd;
    if (serverTime.length() == 5) g_server_time_hhmm = serverTime;
    if (ldrStr.length() > 0) g_ldr_dark_high = (ldrStr == "true");

    if (ver > 0 && ver != g_remote_cfg_version) {
        g_remote_cfg_version = ver;
        if (nightIp.length() >= 7) g_night_cam_ip = nightIp;
        if (ldrSamplesStr.length() > 0) {
            int ls = ldrSamplesStr.toInt();
            if (ls >= 5 && ls <= 200) g_ldr_samples = ls;
        }
        if (ldrThreshStr.length() > 0) {
            int lt = ldrThreshStr.toInt();
            if (lt >= 100 && lt <= 4000) g_ldr_threshold = lt;
        }
        if (threshStr.length() > 0) {
            float tv = threshStr.toFloat() / 100.0f;
            if (tv >= 0.20f && tv <= 0.90f) g_confidence_threshold_user = tv;
        }
        if (newWifiSsid.length() > 0 && (newWifiSsid != g_wifi_ssid || (newWifiPass.length() > 0 && newWifiPass != g_wifi_pass))) {
            applyNewWifiCredentials(newWifiSsid, newWifiPass);
        }
        DUAL_PRINTF("[CONFIG-SYNC] Applied v%d -> mode=%s, manual=%s, thresh=%.0f%%, schedule=%s-%s, server_time=%s\n",
                    ver, g_switch_mode.c_str(), g_manual_vision.c_str(),
                    g_confidence_threshold_user * 100.0f,
                    g_night_start_hhmm.c_str(), g_night_end_hhmm.c_str(),
                    g_server_time_hhmm.c_str());
    }

    if (g_switch_mode == "manual") {
        int target = (g_manual_vision == "night") ? MODE_NIGHT_VISION : MODE_DAY_VISION;
        applyVisionModeImmediate(target);
    } else if (g_switch_mode == "schedule" && g_server_time_hhmm.length() == 5) {
        int target = isTimeInNightWindow(g_server_time_hhmm, g_night_start_hhmm, g_night_end_hhmm)
                     ? MODE_NIGHT_VISION : MODE_DAY_VISION;
        applyVisionModeImmediate(target);
    }
}

void loop() {
    if (ENABLE_WIFI) {
        // Automatic background Wi-Fi health check & instant reconnection
        static uint32_t s_last_wifi_check = 0;
        if (millis() - s_last_wifi_check > 5000) {
            s_last_wifi_check = millis();
            if (WiFi.status() != WL_CONNECTED && strlen(WIFI_SSID) > 0) {
                DUAL_PRINTLN("[WIFI] Connection lost! Reconnecting to router...");
                WiFi.reconnect();
            }
        }

        // Poll server for Manual / LDR / Time-Based camera switching config every 4s
        static uint32_t s_last_cfg_sync = 0;
        if (millis() - s_last_cfg_sync > 4000) {
            s_last_cfg_sync = millis();
            syncRemoteDeviceConfig();
        }

        server.handleClient();
    }

#if defined(LDR_SENSOR_PIN) && (LDR_SENSOR_PIN >= 0)
    // Analog 12-bit LDR Sensor-Triggered Mode (averaged over g_ldr_samples with stability debounce)
    static uint32_t s_last_ldr_check = 0;
    static int s_ldr_confirm_count = 0;
    static int s_ldr_pending_mode = -1;
    if (g_switch_mode == "ldr" && (millis() - s_last_ldr_check > 1800)) {
        s_last_ldr_check = millis();
        long total = 0;
        int samples = g_ldr_samples;
        if (samples < 5) samples = 5;
        if (samples > 200) samples = 200;
        for (int i = 0; i < samples; i++) {
            total += analogRead(LDR_SENSOR_PIN);
            delay(5);
        }
        int avgVal = (int)(total / samples);
        bool is_dark = g_ldr_dark_high ? (avgVal >= g_ldr_threshold) : (avgVal <= g_ldr_threshold);
        int desired = is_dark ? MODE_NIGHT_VISION : MODE_DAY_VISION;
        if (desired != g_active_vision_mode) {
            if (s_ldr_pending_mode == desired) {
                s_ldr_confirm_count++;
            } else {
                s_ldr_pending_mode = desired;
                s_ldr_confirm_count = 1;
            }
            if (s_ldr_confirm_count >= 2) {
                s_ldr_confirm_count = 0;
                DUAL_PRINTF("[LDR] Avg=%d (Thresh=%d, Samples=%d) -> Switching to %s + IR Illuminator %s\n",
                            avgVal, g_ldr_threshold, samples,
                            (desired == MODE_NIGHT_VISION) ? "NIGHT" : "DAY",
                            (desired == MODE_NIGHT_VISION) ? "ON" : "OFF");
                applyVisionModeImmediate(desired);
            }
        } else {
            s_ldr_confirm_count = 0;
            s_ldr_pending_mode = -1;
        }
    }
#endif

    // Check physical BOOT button (GPIO 0) with debouncing: triggers 5-second scan!
    static uint32_t last_btn_check = 0;
    static uint8_t s_btn_low_count = 0;
    if (millis() - last_btn_check > 50) {
        last_btn_check = millis();
        if (digitalRead(0) == LOW) { // Button held LOW
            if (s_btn_low_count < 250) s_btn_low_count++;
            if (s_btn_low_count == 3) { // Require stable ~150ms press to eliminate RF noise
                if (!g_scan_active) {
                    DUAL_PRINTLN("[BUTTON] Physical BOOT Button (GPIO 0) Pressed! Triggering 5s Scan...");
                    triggerScan(5000);
                }
            }
        } else {
            s_btn_low_count = 0;
        }
    }

    delay(2);
}
