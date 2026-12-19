# ESP32-S3 N16R8 + External Night-Vision ESP32-CAM Setup Guide

This firmware runs **Day Vision** on the **ESP32-S3 N16R8** onboard camera and automatically switches to a **separate ESP32-CAM module** over Wi-Fi when you click **Night Vision** in the Web Dashboard.

---

## 1. Do You Need to Upload Code to the Separate ESP32-CAM?

**Yes.** The separate Night-Vision ESP32-CAM must run firmware that connects to your Wi-Fi and serves JPEG snapshots at `http://<NIGHT_CAM_IP>/capture`.

You do **not** need to write custom code for it. Use the built-in **`CameraWebServer`** example from Arduino IDE:

### Steps for the Night-Vision ESP32-CAM
1. Open Arduino IDE and go to:
   **File > Examples > ESP32 > Camera > CameraWebServer**
2. In `CameraWebServer.ino`, select your camera model by uncommenting `#define CAMERA_MODEL_AI_THINKER` (and make sure all other `CAMERA_MODEL_*` lines are commented out).
3. Set your **2.4 GHz Wi-Fi credentials** (must be the **same Wi-Fi network** as your ESP32-S3):
   ```cpp
   const char* ssid = "YOUR_WIFI_SSID";
   const char* password = "YOUR_WIFI_PASSWORD";
   ```
4. Under **Tools > Board**, select **`AI Thinker ESP32-CAM`** (or your specific ESP32-CAM board).
5. Connect the ESP32-CAM via USB-TTL/FTDI (connect `GPIO 0` to `GND` for flashing mode), click **Upload**, then disconnect `GPIO 0` from `GND` and press **RST**.
6. Open **Serial Monitor** at `115200` baud and note the printed IP address (for example: `192.168.31.151`).

*(Optional: In your Wi-Fi router settings, reserve a static DHCP IP for this ESP32-CAM so its IP never changes after a reboot.)*

---

## 2. Configure & Flash the ESP32-S3 N16R8 (Main AI Unit)

### A. Arduino IDE Library Setup (Windows)
1. Set **File > Preferences > Sketchbook location** to a local folder outside OneDrive, such as:
   `C:\ArduinoSketchbook`
2. Restart Arduino IDE, open **Library Manager**, and install **`Chirale_TensorFLowLite`**.
   *(Remove any conflicting `TensorFlowLite_ESP32` folder from `C:\Users\<user>\AppData\Local\Arduino15\libraries\` if using ESP32 Core 3.x.)*
3. Add `#include <Chirale_TensorFlowLite.h>` at the top of `esp32s3_human_dog_detection.ino` and above `#include "tensorflow/lite/micro/micro_interpreter.h"` in `inference_engine.cpp`.

### B. Configure Night-CAM IP in `app_config.h`
Open [`app_config.h`](app_config.h) and set:
```cpp
#define ENABLE_EXTERNAL_NIGHT_CAM  true
#define NIGHT_CAM_IP               "192.168.31.151"   // Replace with your ESP32-CAM IP
#define NIGHT_CAM_CAPTURE_PATH     "/capture"
```
Also verify your `WIFI_SSID` and `WIFI_PASSWORD` in [`app_config.h`](app_config.h).

### C. Board Settings & Upload
Select:
- **Board:** `ESP32S3 Dev Module`
- **PSRAM:** `OPI PSRAM`
- **Flash Size:** `16MB (128Mb)`
- **Partition Scheme:** `16M Flash (3MB APP/9.9MB FATFS)`

Click **Upload** to flash the ESP32-S3 N16R8.

---

## 3. How Day / Night Switching Works

1. Open the ESP32-S3 Web Dashboard in your browser (`http://<ESP32-S3-IP>` or `http://esp32-cam.local`).
2. **Day Vision (default):** Uses the ESP32-S3 N16R8 onboard RGB camera and the Day TFLite model (`g_model_data_day`).
3. **Click Night Vision:**
   - The ESP32-S3 switches to the Night TFLite model (`g_model_data_night`).
   - It automatically pulls live JPEG frames from `http://<NIGHT_CAM_IP>/capture` over Wi-Fi.
   - The Web Dashboard live feed, 5-second scan inference, and Firebase alert snapshots all switch to the external Night-Vision ESP32-CAM.
4. **Updating IP from Browser:** If your Night ESP-CAM IP changes later, enter the new IP in the **Night ESP-CAM IP** box in the Web Dashboard and click **Save IP** (no reflashing needed).
