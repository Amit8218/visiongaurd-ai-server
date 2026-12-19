#!/usr/bin/env python3
"""
================================================================================
VisionGuard AI - Python Cloud Alert Dispatcher (Firebase & Local Backups)
================================================================================
Receives real-time detection snapshots from the ESP32-S3 and automatically:
  1. Uploads snapshots to Firebase Cloud Storage and broadcasts FCM push alerts.
  2. Archives snapshots locally in 'saved_snapshots/' with timestamps.
================================================================================
"""

import os
import sys
import json
import time
import re
import argparse
import http.server
import socketserver
from datetime import datetime

# Force UTF-8 on Windows Console to prevent encoding crashes
if sys.platform.startswith("win"):
    try:
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    except Exception:
        pass

CONFIG_FILE = "cloud_config.json"
DEFAULT_CONFIG = {
    "server": {
        "host": "0.0.0.0",
        "port": 5000,
        "save_local_snapshots": True,
        "snapshots_dir": "saved_snapshots"
    },
    "firebase": {
        "enabled": True,
        "service_account_key": "./serviceAccountKey.json",
        "storage_bucket": "YOUR_PROJECT_ID.appspot.com",
        "fcm_topic": "security_alerts"
    }
}

# ==============================================================================
# CONFIG LOADER
# ==============================================================================
def load_config(path=CONFIG_FILE):
    if not os.path.exists(path):
        with open(path, "w", encoding="utf-8") as f:
            json.dump(DEFAULT_CONFIG, f, indent=2)
        print(f"[CONFIG] Created default configuration file: {path}")
        return DEFAULT_CONFIG
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except Exception as e:
        print(f"[!] Error reading config file {path}: {e}")
        return DEFAULT_CONFIG

# ==============================================================================
# FIREBASE DISPATCHER (Firebase Storage + FCM)
# ==============================================================================
g_firebase_initialized = False

def init_firebase(service_account_path, storage_bucket):
    global g_firebase_initialized
    if g_firebase_initialized:
        return True

    try:
        import firebase_admin
        from firebase_admin import credentials

        if not os.path.exists(service_account_path):
            print(f"[FIREBASE] Key file '{service_account_path}' not found.")
            return False

        cred = credentials.Certificate(service_account_path)
        firebase_admin.initialize_app(cred, {
            'storageBucket': storage_bucket
        })
        g_firebase_initialized = True
        print(f"[FIREBASE] Initialized with bucket: {storage_bucket}")
        return True
    except ImportError:
        print("[FIREBASE] 'firebase-admin' library not installed. Run: pip install firebase-admin")
        return False
    except Exception as e:
        print(f"[FIREBASE] Init error: {e}")
        return False

def send_firebase_alert(service_account_path, storage_bucket, fcm_topic, photo_bytes, filename, metadata):
    """
    Uploads photo to Firebase Storage and broadcasts notification to FCM topic.
    """
    if not init_firebase(service_account_path, storage_bucket):
        return False, "Firebase not initialized"

    try:
        from firebase_admin import storage, messaging

        # 1. Upload to Firebase Cloud Storage
        bucket = storage.bucket()
        blob = bucket.blob(f"snapshots/{filename}")
        blob.upload_from_string(photo_bytes, content_type="image/jpeg")
        blob.make_public()
        image_url = blob.public_url

        # 2. Broadcast FCM Notification
        label = metadata.get("label", "TARGET")
        confidence = float(metadata.get("confidence", 0.90))
        raw_dev = metadata.get("device_id", "Unit 1")
        device_id = "Unit 1" if (not raw_dev or "esp32" in str(raw_dev).lower()) else raw_dev
        vision_mode = metadata.get("vision_mode", "DAY")

        title = f"🚨 Unit 1: {label} Detected!"
        body = f"Alert from {device_id} | Confidence: {int(confidence * 100)}% ({vision_mode} Mode)"

        message = messaging.Message(
            topic=fcm_topic,
            notification=messaging.Notification(
                title=title,
                body=body,
                image=image_url
            ),
            data={
                "label": label,
                "confidence": str(confidence),
                "device_id": device_id,
                "vision_mode": vision_mode,
                "snapshot_url": image_url,
                "timestamp": datetime.utcnow().isoformat() + "Z"
            },
            android=messaging.AndroidConfig(
                priority="high",
                notification=messaging.AndroidNotification(
                    channel_id="security_alerts_channel",
                    image=image_url
                )
            )
        )
        response = messaging.send(message)
        print(f"[FIREBASE] Sent FCM push to '{fcm_topic}': {response}")
        return True, image_url
    except Exception as e:
        print(f"[FIREBASE] Error sending alert: {e}")
        return False, str(e)

# ==============================================================================
# HTTP SERVER (Receives from ESP32-S3)
# ==============================================================================
class EdgeAIRequestHandler(http.server.BaseHTTPRequestHandler):
    def send_cors_headers(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")

    def do_OPTIONS(self):
        self.send_response(200)
        self.send_cors_headers()
        self.end_headers()

    def do_GET(self):
        if self.path == "/api/v1/health":
            self.send_response(200)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            status = {
                "status": "online",
                "service": "VisionGuard Python Cloud Dispatcher",
                "firebase_enabled": self.server.config.get("firebase", {}).get("enabled", False),
                "timestamp": datetime.utcnow().isoformat() + "Z"
            }
            self.wfile.write(json.dumps(status).encode("utf-8"))
            return

        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        if self.path == "/api/v1/alerts":
            content_type = self.headers.get("Content-Type", "")
            content_length = int(self.headers.get("Content-Length", 0))

            if "multipart/form-data" not in content_type:
                self.send_response(400)
                self.end_headers()
                self.wfile.write(b"Expected multipart/form-data")
                return

            boundary_match = re.search(r"boundary=(.+)", content_type)
            if not boundary_match:
                self.send_response(400)
                self.end_headers()
                return

            boundary = boundary_match.group(1).strip()
            raw_data = self.rfile.read(content_length)

            delimiter = f"--{boundary}".encode("latin1")
            parts = raw_data.split(delimiter)

            metadata_dict = {}
            jpeg_bytes = None

            for part in parts:
                if not part or part == b"--\r\n" or part == b"--":
                    continue
                header_part, _, body = part.partition(b"\r\n\r\n")
                body = body.rstrip(b"\r\n")
                header_str = header_part.decode("latin1", errors="ignore")

                if 'name="metadata"' in header_str:
                    try:
                        metadata_dict = json.loads(body.decode("utf-8", errors="ignore"))
                    except Exception:
                        pass
                elif 'name="snapshot"' in header_str or 'filename=' in header_str:
                    jpeg_bytes = body

            label = str(metadata_dict.get("label", "TARGET")).upper()
            confidence = float(metadata_dict.get("confidence", 0.90))
            raw_dev = metadata_dict.get("device_id", "Unit 1")
            device_id = "Unit 1" if (not raw_dev or "esp32" in str(raw_dev).lower()) else raw_dev
            metadata_dict["device_id"] = device_id
            vision_mode = str(metadata_dict.get("vision_mode", "DAY")).upper()

            timestamp_str = datetime.utcnow().strftime("%Y-%m-%d %H:%M:%S")
            file_ts = datetime.utcnow().strftime("%Y%m%d_%H%M%S")
            filename = f"alert_{file_ts}_{int(time.time()*1000)%10000}.jpg"

            print("----------------------------------------------------------------")
            print(f"🚨 [DETECTION INGESTED] {label} ({(confidence*100):.1f}%) | Node: {device_id} | Mode: {vision_mode}")

            # Save locally if enabled
            if self.server.config.get("server", {}).get("save_local_snapshots", True) and jpeg_bytes:
                s_dir = self.server.config.get("server", {}).get("snapshots_dir", "saved_snapshots")
                os.makedirs(s_dir, exist_ok=True)
                local_path = os.path.join(s_dir, filename)
                with open(local_path, "wb") as f:
                    f.write(jpeg_bytes)
                print(f"[DISK] Snapshot archived to {local_path} ({len(jpeg_bytes)} bytes)")

            results = {}

            # Forward to Firebase (Storage + FCM)
            fb_cfg = self.server.config.get("firebase", {})
            if fb_cfg.get("enabled", False) and jpeg_bytes:
                fb_ok, fb_resp = send_firebase_alert(
                    service_account_path=fb_cfg.get("service_account_key"),
                    storage_bucket=fb_cfg.get("storage_bucket"),
                    fcm_topic=fb_cfg.get("fcm_topic", "security_alerts"),
                    photo_bytes=jpeg_bytes,
                    filename=filename,
                    metadata=metadata_dict
                )
                results["firebase"] = {"success": fb_ok, "response": fb_resp}

            # Respond to ESP32-S3
            self.send_response(201)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps({"success": True, "results": results}).encode("utf-8"))
            return

        self.send_response(404)
        self.end_headers()

# ==============================================================================
# TEST RUNNER (--test)
# ==============================================================================
def run_test(config):
    print("================================================================")
    print("🧪 VisionGuard AI: Testing Firebase Cloud Alert Forwarding")
    print("================================================================")

    # Load test image
    sample_img = "debug_snapshot.jpg"
    if not os.path.exists(sample_img):
        sample_img = "user_person_crop.jpg"

    if os.path.exists(sample_img):
        with open(sample_img, "rb") as f:
            test_photo = f.read()
        print(f"[TEST] Using test image '{sample_img}' ({len(test_photo)} bytes)")
    else:
        # Minimal synthetic JPEG
        test_photo = b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\xFF\xD9"
        print("[TEST] Using synthetic JPEG buffer")

    # Test Firebase
    fb_cfg = config.get("firebase", {})
    if fb_cfg.get("enabled", False):
        print("\n[TESTING FIREBASE] Uploading to Firebase Storage & triggering FCM...")
        ok, resp = send_firebase_alert(
            service_account_path=fb_cfg.get("service_account_key"),
            storage_bucket=fb_cfg.get("storage_bucket"),
            fcm_topic=fb_cfg.get("fcm_topic", "security_alerts"),
            photo_bytes=test_photo,
            filename="test_snapshot.jpg",
            metadata={"label": "HUMAN", "confidence": 0.95, "device_id": "test_node", "vision_mode": "DAY"}
        )
        if ok:
            print(f"✅ [FIREBASE SUCCESS] Image URL: {resp}")
        else:
            print(f"❌ [FIREBASE FAILED] {resp}")
    else:
        print("\n[FIREBASE] Disabled in cloud_config.json")

# ==============================================================================
# MAIN ENTRY POINT
# ==============================================================================
def main():
    parser = argparse.ArgumentParser(description="VisionGuard AI Python Cloud Dispatcher")
    parser.add_argument("--config", type=str, default=CONFIG_FILE, help="Path to config file")
    parser.add_argument("--test", action="store_true", help="Send test alert to Firebase and exit")
    parser.add_argument("--port", type=int, default=None, help="Port to listen on (default from config)")
    args = parser.parse_args()

    config = load_config(args.config)

    if args.test:
        run_test(config)
        return

    port = args.port or config.get("server", {}).get("port", 5000)
    host = config.get("server", {}).get("host", "0.0.0.0")

    fb_enabled = config.get("firebase", {}).get("enabled", False)

    print("================================================================")
    print("🛡️  VisionGuard AI - Python Cloud Alert Dispatcher")
    print("================================================================")
    print(f"📡 Listening on:      http://{host}:{port}/api/v1/alerts")
    print(f"🔥 Firebase Storage:  {'ENABLED' if fb_enabled else 'DISABLED'}")
    print("----------------------------------------------------------------")
    print("👉 How to test Firebase immediately:")
    print("   1. Open cloud_config.json and set storage_bucket & service_account_key")
    print("   2. Run: python python_cloud_dispatcher.py --test")
    print("================================================================")

    socketserver.TCPServer.allow_reuse_address = True
    server = socketserver.ThreadingTCPServer((host, port), EdgeAIRequestHandler)
    server.config = config

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[!] Shutting down server.")

if __name__ == "__main__":
    main()
