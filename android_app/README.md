# VisionGuard AI - Android Mobile Application

Native Android App built with Kotlin, Jetpack, Material 3, and Firebase Cloud Messaging (FCM). It connects seamlessly to the VisionGuard Edge-AI pipeline to receive real-time heads-up push notifications with expandable JPEG snapshots and browse past detection history.

---

## Key Features

1. **Rich Push Notifications (`NotificationCompat.BigPictureStyle`)**:
   - Subscribes to the broadcast topic `security_alerts`.
   - Downloads and expands high-resolution JPEG snapshots right inside the Android notification tray.
   - Users can review human or animal detections without even unlocking or opening the app.
2. **Real-time Alert Feed (`MainActivity`)**:
   - Modern Material 3 cards with thumbnail previews.
   - Detection classification badges (Human, Dog, Tiger, Bear).
   - Confidence percentage meters and timestamps.
   - Vision mode indicators (☀️ Day RGB vs. 🌙 Night NoIR).
   - Pull-to-refresh to fetch live logs from backend `GET /api/v1/alerts`.
3. **Detail Snapshot Screen (`AlertDetailActivity`)**:
   - Full resolution zoom view of the captured frame.
   - Detailed telemetry metrics (device ID, confidence, inference timestamp).
4. **Dynamic Backend Configuration**:
   - Gear icon in the top bar allows updating the Backend Server URL (e.g. `http://192.168.1.50:5000`) without recompiling the app!

---

## Setup & Running with Android Studio

### Step 1: Add Firebase `google-services.json`
1. Go to your [Firebase Console](https://console.firebase.google.com/).
2. Create or select your project.
3. Add an Android app with package name:
   ```
   com.security.visionguard
   ```
4. Download `google-services.json` and place it in the `android_app/app/` folder:
   ```
   android_app/app/google-services.json
   ```

### Step 2: Open and Run
1. Open **Android Studio** -> Click **Open** -> Select the `android_app` folder.
2. Let Gradle sync dependencies.
3. Connect your Android phone (or launch an Emulator with Google Play Services).
4. Click **Run (Shift + F10)**.

### Step 3: Configure Server IP
1. Tap the **Settings ⚙️** icon in the top right corner of the app.
2. Enter your backend server's local IP (e.g., `http://192.168.1.100:5000`).
3. Tap **Save**. The app will immediately fetch the snapshot feed!
