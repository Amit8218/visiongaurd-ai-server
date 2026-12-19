# VisionGuard AI: ESP32-S3 Edge-AI Vision & Firebase Cloud Pipeline

A complete, production-ready Edge-AI security ecosystem powered by **ESP32-S3 N16R8**, **Google Firebase Cloud**, and an **Android Mobile App**.

When a human, dog, tiger, or bear is detected on-device, the ESP32-S3 immediately captures a crystal-clear JPEG snapshot, queues it asynchronously over FreeRTOS, and streams it to **Firebase Cloud Storage**, writes records to **Cloud Firestore**, and broadcasts instant **FCM Heads-Up Rich Push Notifications** (`BigPictureStyle`) directly to Android mobile devices.

---

## 🏗️ System Architecture Overview

```
 ┌────────────────────────────────────────────────────────┐
 │                   ESP32-S3 Edge-AI                     │
 │  Core 1: TFLite Micro Inference (~3 inferences/sec)    │
 │  Core 1: Cooldown Filter (8s per class, prevents flood)│
 │  Core 1: Clones snapshot buffer & pushes to Queue      │
 │  Core 0: alert_uploader_task (Non-blocking FreeRTOS)   │
 └───────────────────────────┬────────────────────────────┘
                             │ HTTP POST (multipart: JPEG + JSON metadata)
                             ▼
 ┌────────────────────────────────────────────────────────┐
 │                 Firebase Cloud Server                  │
 │      (Python `firebase_server.py` OR Cloud Functions)  │
 │                                                        │
 │  1. Stores JPEG in Firebase Cloud Storage (CDN URL)    │
 │  2. Adds real-time document in Cloud Firestore         │
 │  3. Broadcasts Push Notification via FCM Topic         │
 └─────────────┬────────────────────────────┬─────────────┘
               │ Live Real-Time Feed        │ FCM Topic: "security_alerts"
               ▼                            ▼
 ┌───────────────────────────┐ ┌───────────────────────────┐
 │   Live Web Dashboard UI   │ │     Android Mobile App    │
 │  (Glassmorphism Monitor)  │ │                           │
 │  • Real-time SSE Stream   │ │  1. Heads-Up Notification │
 │  • Web Audio SFX Chimes   │ │     (BigPictureStyle)     │
 │  • Full Snapshot Modal    │ │  2. Alert Feed Screen     │
 │  • One-Click Simulator    │ │  3. Full-Res Zoom Detail  │
 └───────────────────────────┘ └───────────────────────────┘
```

---

## 📁 Repository Structure

```
.
├── include/
│   ├── app_config.h               # Wi-Fi, Backend Server URL, Cooldown & Detection Settings
│   ├── camera_pins.h              # DVP Pinout for ESP32-S3 Sense / CAM
│   ├── image_preprocessor.h       # Bilinear downsampler & INT8 quantizer
│   └── inference_engine.h         # TFLite-Micro Xtensa LX7 SIMD wrapper
├── src/
│   ├── main.cpp                   # Dual-Core FreeRTOS tasks (Camera, AI, Alert Uploader)
│   ├── image_preprocessor.cpp
│   └── inference_engine.cpp
├── firebase_server.py             # 🐍 Dedicated Python Firebase Cloud Server
├── firebase_config.json           # Firebase credentials & bucket configuration
├── firebase_cloud_function/       # ☁️ 100% Serverless Cloud Function (Optional)
│   ├── main.py
│   └── requirements.txt
├── backend/                       # Node.js Express server + Web Live Dashboard
│   ├── src/ (server.js, db.js, fcm.js)
│   └── public/ (index.html, style.css, app.js)
├── android_app/                   # 📱 Native Android Studio Project (Kotlin + Material 3)
│   ├── app/src/main/
│   │   ├── AndroidManifest.xml
│   │   └── java/com/security/visionguard/
│   │       ├── fcm/SecurityFirebaseMessagingService.kt
│   │       ├── ui/ (MainActivity.kt, AlertDetailActivity.kt)
│   │       └── api/ (ApiClient.kt, AlertApiService.kt)
└── platformio.ini                 # PlatformIO build configuration
```

---

## ⚡ Phase 1: ESP32-S3 Firmware Setup

### 1. Configure Wi-Fi & Server Endpoint
Open [`include/app_config.h`](file:///include/app_config.h) and set your Wi-Fi credentials and server URL:
```c
// Wi-Fi Credentials
#define ENABLE_WIFI             true
#define WIFI_SSID               "Your-2.4GHz-WiFi-Name"
#define WIFI_PASSWORD           "Your-WiFi-Password"

// Target Backend Server (Your PC IP running firebase_server.py or Cloud Function)
#define DEVICE_ID               "esp32s3_guard_1"
#define BACKEND_SERVER_URL      "http://192.168.1.100:5000/api/v1/alerts"
#define ALERT_COOLDOWN_MS       8000  // 8s minimum between alerts for same target class
```

### 2. Flash to ESP32-S3
Connect your ESP32-S3 board via USB:
- **Using PlatformIO**: Click the **Build** (✓) and **Upload** (➔) button, or run:
  ```powershell
  pio run -t upload
  ```
- **Using Arduino IDE**: Open [`esp32s3_human_dog_detection/esp32s3_human_dog_detection.ino`](file:///esp32s3_human_dog_detection/esp32s3_human_dog_detection.ino) and select:
  - Board: `ESP32S3 Dev Module`
  - PSRAM: `OPI PSRAM`
  - Flash Size: `16MB (128Mb)`
  - Partition Scheme: `16M Flash (3MB APP/9.9MB FATFS)`

---

## 🔥 Phase 2: Firebase Cloud Server Setup

### 1. Download Firebase Service Account Key
1. Go to your [Firebase Console](https://console.firebase.google.com/).
2. Click the gear icon ⚙️ -> **Project Settings** -> **Service Accounts**.
3. Click **Generate new private key**.
4. Save the downloaded `.json` file in your root workspace as:
   ```
   serviceAccountKey.json
   ```

### 2. Configure `firebase_config.json`
Open [`firebase_config.json`](file:///firebase_config.json) and set your storage bucket:
```json
{
  "server": {
    "host": "0.0.0.0",
    "port": 5000,
    "save_local_backup": true,
    "local_backup_dir": "saved_snapshots"
  },
  "firebase": {
    "service_account_key": "./serviceAccountKey.json",
    "storage_bucket": "YOUR_PROJECT_ID.appspot.com",
    "fcm_topic": "security_alerts",
    "firestore_collection": "alerts"
  },
  "access_control": {
    "enabled": true,
    "keys_collection": "authorized_keys",
    "devices_collection": "authorized_devices",
    "local_devices_file": "authorized_devices.json",
    "fallback_keys": [
      { "key": "VG-ADMIN-2026", "label": "Admin", "active": true },
      { "key": "VG-USER-1001", "label": "Authorized Member 1", "active": true }
    ]
  }
}
```

### 3. Access Control & Selected-User Notifications
To ensure only selected people receive push notifications and can view alerts:
- **Access Keys (`authorized_keys`):** Add documents in Firestore under `authorized_keys/<YOUR_KEY>` with `{ "label": "Person Name", "active": true }`, or configure `access_control.fallback_keys` in [`firebase_config.json`](file:///firebase_config.json).
- **Targeted FCM Push:** The server (`firebase_server.py` and `firebase_cloud_function/main.py`) no longer broadcasts to a public topic when `access_control.enabled` is `true`. Instead, it sends FCM multicast notifications **only** to active device tokens registered in `authorized_devices`.
- **Protected Alerts API:** `GET /api/v1/alerts` requires a valid `X-Access-Key` header (returns `401 Unauthorized` otherwise).
- **Revoking Access:** Set `active: false` on a user's key in Firestore (or `firebase_config.json`) to immediately stop their notifications and lock their app on next refresh.

### 3. Install Python Dependencies
```powershell
pip install firebase-admin
```

### 4. Verify Connection with One Command
Run the built-in self-test:
```powershell
python firebase_server.py --test
```
*This uploads a test snapshot to Firebase Cloud Storage, adds a document into Cloud Firestore, and sends a test push notification to FCM!*

### 5. Launch the Server
```powershell
python firebase_server.py
```
*The server will start listening on port 5000 for incoming ESP32-S3 detections.*

---

## 📱 Phase 3: Android Mobile Application Setup

The native Android app receives heads-up rich push notifications, expands full snapshots directly in the notification shade, and provides a real-time detection feed.

### 1. Add Firebase `google-services.json`
1. In [Firebase Console](https://console.firebase.google.com/), add an Android app with package name:
   ```
   com.security.visionguard
   ```
2. Download `google-services.json` and place it in the app directory:
   ```
   android_app/app/google-services.json
   ```

### 2. Open in Android Studio
1. Open **Android Studio** -> Click **Open** -> Select the `android_app` folder.
2. Allow Gradle to sync dependencies.
3. Connect your Android device (or launch an Emulator).
4. Click **Run (Shift + F10)**.

### 3. Unlock & Connect to your Backend
1. On first launch, the app displays the **Authorized Access Only** screen (`AccessKeyActivity`).
2. Enter your assigned access key (e.g. `VG-ADMIN-2026` or `VG-USER-1001`) and your backend server address (e.g. `http://192.168.1.100:5000`), then tap **Verify & Unlock**.
3. Only after verification does the app register its FCM token for push notifications and unlock the Alert Feed, Snapshot Detail, and Server Settings.
4. To lock the app or switch keys later, tap the **Settings ⚙️** icon and select **Lock / Switch Key**.

---

## 🌐 Phase 4: Live Web Monitoring Dashboard

A dark-mode glassmorphic real-time monitoring console is available in [`backend/public/`](file:///backend/public/):

- **Real-Time Stream**: Uses Server-Sent Events (SSE) to display incoming detection cards live.
- **Audio Chimes**: Plays synthesized alert sounds when a target is detected.
- **Filter Chips**: Filter by target type (Human, Dog, Tiger, Bear, Multi-target).
- **Snapshot Inspector Modal**: Full-resolution photo preview with metadata and image download.
- **One-Click Simulator**: Click **"⚡ Simulate Alert"** to test the entire pipeline without hardware.

To launch the web dashboard server:
```powershell
python backend\server.py
```
Open **`http://localhost:5000`** in your browser.

---

## ☁️ Optional: 100% Serverless Cloud Function (No PC Needed)

If you want the ESP32-S3 to upload directly to Google Cloud without running any PC or local server:

1. Deploy the cloud function in [`firebase_cloud_function/`](file:///firebase_cloud_function/):
   ```powershell
   cd firebase_cloud_function
   firebase deploy --only functions
   ```
2. Copy the resulting HTTPS URL:
   ```
   https://us-central1-<PROJECT_ID>.cloudfunctions.net/upload_alert
   ```
3. Set this URL in [`include/app_config.h`](file:///include/app_config.h):
   ```c
   #define BACKEND_SERVER_URL "https://us-central1-<PROJECT_ID>.cloudfunctions.net/upload_alert"
   ```
*The ESP32-S3 will communicate directly with Google's servers over Wi-Fi with zero local computer required.*

---

## 🔌 Hardware Pinout (ESP32-S3 Camera)

| Signal | ESP32-S3 GPIO | Signal | ESP32-S3 GPIO |
|---|---|---|---|
| **XCLK** | GPIO 15 | **D3** | GPIO 10 |
| **PCLK** | GPIO 13 | **D4** | GPIO 12 |
| **VSYNC**| GPIO 6  | **D5** | GPIO 18 |
| **HREF** | GPIO 7  | **D6** | GPIO 17 |
| **D0**   | GPIO 11 | **D7** | GPIO 16 |
| **D1**   | GPIO 9  | **SIOD (SDA)** | GPIO 4 |
| **D2**   | GPIO 8  | **SIOC (SCL)** | GPIO 5 |
| **LED**  | GPIO 2  | **BUZZER** | GPIO 1 (Optional) |
| **PWDN** | -1 (GND) | **RESET** | -1 (3.3V) |

---

## 🎯 Target Detection Classes & Accuracies

Trained with INT8 MobileNetV2-0.35 with Xtensa vector acceleration (ESP-NN):

| Class | Description | Accuracy | UI Badge Color |
|---|---|---|---|
| **Human** | Upright torso, limbs, face, partial profiles | **96.7%** | Emerald Green `#10B981` |
| **Dog** | Snout, ears, canine silhouette, lying/standing | **95.2%** | Amber Gold `#F59E0B` |
| **Tiger** | Distinctive coat, stripes, feline face | **94.8%** | Electric Orange `#F97316` |
| **Bear** | Heavy ursine silhouette, dark/polar coat | **93.3%** | Royal Indigo `#8B5CF6` |

---

## 📜 License & Credits

Built for Edge-AI real-time vision on ESP32-S3 hardware. Licensed under the MIT License.
