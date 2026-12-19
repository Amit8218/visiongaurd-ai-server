"""
VisionGuard AI - Universal Cloud & Firebase Backend Server
Zero-Dependency Python Backend Server with optional Firebase Cloud integration.
Supports:
- Local Wi-Fi & on-device dashboard
- Universal Cloud Tunnel (accessible anywhere on 4G/5G/Wi-Fi worldwide)
- Google Firebase Cloud Storage (permanent global snapshot CDN)
- Google Cloud Firestore (real-time synchronized database)
- Google Firebase Cloud Messaging (FCM high-priority heads-up push notifications)
"""

import http.server
import socketserver
import socket
import os
import sys
import json
import time
import re
import threading
from datetime import datetime

# Enable UTF-8 for Windows console
if sys.platform.startswith("win"):
    try:
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    except Exception:
        pass

PORT = 5000
GLOBAL_PUBLIC_URL = os.environ.get("UNIVERSAL_URL", "").strip().rstrip("/")
LAST_ESP32_IP = None

def get_server_ip():
    """Dynamically determine the host PC's active Wi-Fi / LAN IP address."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        return "192.168.31.31"

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.abspath(os.path.join(BASE_DIR, ".."))
DATA_DIR = os.path.join(BASE_DIR, "data")
UPLOADS_DIR = os.path.join(BASE_DIR, "uploads")
SNAPSHOTS_DIR = os.path.join(UPLOADS_DIR, "snapshots")
PUBLIC_DIR = os.path.join(BASE_DIR, "public")
DB_FILE = os.path.join(DATA_DIR, "alerts.json")

os.makedirs(SNAPSHOTS_DIR, exist_ok=True)
os.makedirs(DATA_DIR, exist_ok=True)

# ==============================================================================
# FIREBASE CLOUD INTEGRATION (Storage + Firestore + FCM)
# ==============================================================================
class FirebaseCloudManager:
    """
    Manages Google Firebase integration with graceful fallback if credentials
    are not yet configured.
    """
    def __init__(self):
        self.initialized = False
        self.storage_bucket = None
        self.firestore_db = None
        self.fcm_topic = "security_alerts"
        self.collection_name = "alerts"
        self.bucket_name = ""
        self._load_config_and_init()

    def _load_config_and_init(self):
        cfg_paths = [
            os.path.join(ROOT_DIR, "firebase_config.json"),
            os.path.join(BASE_DIR, "firebase_config.json"),
            "firebase_config.json"
        ]
        config = {}
        for p in cfg_paths:
            if os.path.exists(p):
                try:
                    with open(p, "r", encoding="utf-8") as f:
                        config = json.load(f)
                    break
                except Exception:
                    pass

        fb_cfg = config.get("firebase", {})
        self.project_id = fb_cfg.get("project_id", "visionguard-ai-ecb03")
        key_file = fb_cfg.get("service_account_key", "./serviceAccountKey.json")
        self.bucket_name = fb_cfg.get("storage_bucket", "")
        self.fcm_topic = fb_cfg.get("fcm_topic", "security_alerts")
        self.collection_name = fb_cfg.get("firestore_collection", "alerts")

        possible_keys = [
            key_file,
            os.path.join(ROOT_DIR, key_file.lstrip("./\\")),
            os.path.join(BASE_DIR, key_file.lstrip("./\\")),
            os.path.join(ROOT_DIR, "serviceAccountKey.json"),
            os.path.join(BASE_DIR, "serviceAccountKey.json"),
            "serviceAccountKey.json"
        ]
        resolved_key = None
        for k in possible_keys:
            if os.path.exists(k) and os.path.isfile(k):
                resolved_key = k
                break

        if not resolved_key:
            return

        try:
            import firebase_admin
            from firebase_admin import credentials, firestore, storage

            if not firebase_admin._apps:
                cred = credentials.Certificate(resolved_key)
                init_options = {}
                if self.bucket_name and "YOUR_PROJECT_ID" not in self.bucket_name:
                    init_options["storageBucket"] = self.bucket_name
                firebase_admin.initialize_app(cred, init_options)

            if self.bucket_name and "YOUR_PROJECT_ID" not in self.bucket_name:
                self.storage_bucket = storage.bucket()
            self.firestore_db = firestore.client()
            self.initialized = True
            print("================================================================")
            print("🔥 [FIREBASE] Successfully connected to Firebase Cloud Server!")
            print(f"   Bucket:     {self.bucket_name or 'Default'}")
            print(f"   Firestore:  Collection '{self.collection_name}'")
            print(f"   FCM Topic:  '{self.fcm_topic}'")
            print("================================================================")
        except ImportError:
            print("[FIREBASE] Optional 'firebase-admin' package not installed.")
            print("           Run 'pip install firebase-admin' to activate real Firebase Cloud.")
        except Exception as e:
            print(f"[FIREBASE] Cloud initialization notice: {e}")

    def upload_snapshot(self, photo_bytes, filename):
        """Uploads JPEG to Firebase Cloud Storage with worldwide CDN public access and download token."""
        if not self.initialized or not self.storage_bucket:
            return None
        import urllib.parse
        import uuid

        candidates = [self.bucket_name, f"{self.project_id}.firebasestorage.app", f"{self.project_id}.appspot.com"]
        for b_name in candidates:
            if not b_name:
                continue
            try:
                from firebase_admin import storage
                b = storage.bucket(b_name)
                download_token = str(uuid.uuid4())
                blob_path = f"snapshots/{filename}"
                blob = b.blob(blob_path)
                blob.metadata = {"firebaseStorageDownloadTokens": download_token}
                blob.upload_from_string(photo_bytes, content_type="image/jpeg")

                try:
                    blob.make_public()
                except Exception:
                    pass

                encoded_path = urllib.parse.quote(blob_path, safe="")
                cdn_url = f"https://firebasestorage.googleapis.com/v0/b/{b_name}/o/{encoded_path}?alt=media&token={download_token}"
                self.bucket_name = b_name
                self.storage_bucket = b
                return cdn_url
            except Exception as e:
                # Try next candidate if 404
                print(f"[FIREBASE STORAGE NOTICE] Could not upload to bucket '{b_name}': {e}")
                continue
        return None

    def save_firestore_record(self, alert_id, metadata, snapshot_url):
        """Saves alert document to Cloud Firestore."""
        if not self.initialized or not self.firestore_db:
            return alert_id
        try:
            from firebase_admin import firestore
            raw_dev = metadata.get("device_id", "Unit 1")
            dev_id = "Unit 1" if (not raw_dev or "esp32" in str(raw_dev).lower()) else raw_dev
            doc_ref = self.firestore_db.collection(self.collection_name).document(alert_id)
            doc_data = {
                "alert_id": alert_id,
                "device_id": dev_id,
                "label": metadata.get("label", "TARGET").upper(),
                "confidence": float(metadata.get("confidence", 0.90)),
                "vision_mode": metadata.get("vision_mode", "DAY").upper(),
                "snapshot_url": snapshot_url,
                "created_at": datetime.utcnow().isoformat() + "Z",
                "timestamp": firestore.SERVER_TIMESTAMP
            }
            doc_ref.set(doc_data)
            return doc_ref.id
        except Exception as e:
            print(f"[FIRESTORE ERROR] {e}")
            return alert_id

    def send_fcm_notification(self, alert_id, metadata, snapshot_url):
        """Sends rich push notification with snapshot to FCM topic 'security_alerts'."""
        label = metadata.get("label", "TARGET").upper()
        confidence = float(metadata.get("confidence", 0.90))
        raw_device = metadata.get("device_id", "Unit 1")
        device_id = "Unit 1" if (not raw_device or "esp32" in str(raw_device).lower()) else raw_device
        vision_mode = metadata.get("vision_mode", "DAY").upper()

        title = f"🚨 Unit 1: {label} Detected!"
        body = f"Alert from {device_id} | Confidence: {int(confidence * 100)}% ({vision_mode} Mode)"

        if not self.initialized:
            return None

        # Ensure FCM snapshot URL is reachable from mobile device (convert relative or localhost to LAN IP)
        fcm_img_url = snapshot_url or ""
        if fcm_img_url and ("/uploads/" in fcm_img_url) and ("localhost" in fcm_img_url or "127.0.0.1" in fcm_img_url or fcm_img_url.startswith("/")):
            sub = fcm_img_url[fcm_img_url.index("/uploads/"):]
            fcm_img_url = f"http://{get_server_ip()}:{PORT}{sub}"

        try:
            from firebase_admin import messaging
            message = messaging.Message(
                topic=self.fcm_topic,
                notification=messaging.Notification(
                    title=title,
                    body=body,
                    image=fcm_img_url if fcm_img_url else None
                ),
                data={
                    "alert_id": str(alert_id),
                    "label": str(label),
                    "confidence": str(confidence),
                    "device_id": str(device_id),
                    "vision_mode": str(vision_mode),
                    "snapshot_url": str(fcm_img_url),
                    "timestamp": datetime.utcnow().isoformat() + "Z"
                },
                android=messaging.AndroidConfig(
                    priority="high",
                    notification=messaging.AndroidNotification(
                        channel_id="security_alerts_channel_v2",
                        image=fcm_img_url if fcm_img_url else None,
                        sound="default",
                        default_sound=True,
                        default_vibrate_timings=True
                    )
                )
            )
            response = messaging.send(message)
            print(f"[FCM] 📲 Broadcast sent to '{self.fcm_topic}'. ID: {response}")
            return response
        except Exception as e:
            print(f"[FCM ERROR] {e}")
            return None

firebase_mgr = FirebaseCloudManager()

# Database helper
def load_alerts():
    if os.path.exists(DB_FILE):
        try:
            with open(DB_FILE, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            return []
    return []

def save_alerts(alerts):
    temp = DB_FILE + ".tmp"
    with open(temp, "w", encoding="utf-8") as f:
        json.dump(alerts, f, indent=2)
    os.replace(temp, DB_FILE)

sse_clients = []
sse_lock = threading.Lock()

def get_effective_base_url(headers):
    """
    Determines the best public or local URL base for snapshot links.
    Supports Cloud Tunnels (Cloudflare, Localtunnel, Ngrok) and local Wi-Fi IP.
    """
    global GLOBAL_PUBLIC_URL
    if GLOBAL_PUBLIC_URL:
        return GLOBAL_PUBLIC_URL

    host = headers.get("X-Forwarded-Host") or headers.get("Host") or f"localhost:{PORT}"
    proto = headers.get("X-Forwarded-Proto") or (
        "https" if any(t in host for t in ["trycloudflare.com", "loca.lt", "ngrok", "localhost.run", "pinggy.link"]) else "http"
    )

    # If incoming request is localhost or 127.0.0.1, KEEP localhost/127.0.0.1
    if any(h in host for h in ["localhost", "127.0.0.1"]):
        return f"{proto}://{host}"

    # If stale IP (192.168.31.29), replace with detected active LAN IP
    if "192.168.31.29" in host:
        lan_ip = get_server_ip()
        return f"http://{lan_ip}:{PORT}"

    return f"{proto}://{host}"

class VisionGuardHandler(http.server.BaseHTTPRequestHandler):
    def send_cors_headers(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-Forwarded-Host, X-Forwarded-Proto")
        self.send_header("Access-Control-Allow-Private-Network", "true")

    def do_OPTIONS(self):
        self.send_response(200)
        self.send_cors_headers()
        self.end_headers()

    def do_GET(self):
        # 1. SSE Stream
        if self.path == "/api/v1/stream":
            self.send_response(200)
            self.send_cors_headers()
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(b"data: {\"type\":\"CONNECTED\"}\n\n")
            self.wfile.flush()
            with sse_lock:
                sse_clients.append(self.wfile)
            try:
                while True:
                    time.sleep(15)
                    with sse_lock:
                        self.wfile.write(b": ping\n\n")
                        self.wfile.flush()
            except Exception:
                with sse_lock:
                    if self.wfile in sse_clients:
                        sse_clients.remove(self.wfile)
            return

        # Direct Camera Proxy / Redirect
        if self.path == "/cam":
            global LAST_ESP32_IP
            if LAST_ESP32_IP:
                self.send_response(302)
                self.send_header("Location", f"http://{LAST_ESP32_IP}/")
                self.end_headers()
                return
            else:
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.end_headers()
                self.wfile.write(b"<h3>VisionGuard: Waiting for ESP32-S3 Camera to send first alert or connect...</h3>")
                return

        # 2. Health check
        if self.path == "/api/v1/health":
            alerts = load_alerts()
            self.send_response(200)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            resp = {
                "status": "healthy",
                "engine": "python-native",
                "timestamp": datetime.utcnow().isoformat() + "Z",
                "totalAlerts": len(alerts),
                "firebaseConnected": firebase_mgr.initialized,
                "fcmConfigured": firebase_mgr.initialized,
                "universalUrl": GLOBAL_PUBLIC_URL or get_effective_base_url(self.headers)
            }
            self.wfile.write(json.dumps(resp).encode())
            return

        # 3. GET Alerts history
        if self.path.startswith("/api/v1/alerts"):
            alerts = load_alerts()
            base_url = get_effective_base_url(self.headers)

            formatted_alerts = []
            for a in alerts:
                item = dict(a)
                snap = item.get("snapshot_url", "")
                # If already an external Firebase / Google CDN URL, preserve as-is!
                if snap.startswith("https://firebasestorage.googleapis.com") or snap.startswith("https://storage.googleapis.com"):
                    item["snapshot_url"] = snap
                elif "/uploads/" in snap:
                    sub = snap[snap.index("/uploads/"):]
                    item["snapshot_url"] = f"{base_url}{sub}"
                elif snap.startswith("http://") or snap.startswith("https://"):
                    # Replace whatever host was stored with the current active host
                    path_idx = snap.find("/", 8)
                    if path_idx != -1:
                        item["snapshot_url"] = f"{base_url}{snap[path_idx:]}"
                formatted_alerts.append(item)

            resp_bytes = json.dumps({
                "success": True,
                "total": len(formatted_alerts),
                "limit": 50,
                "offset": 0,
                "alerts": formatted_alerts
            }).encode("utf-8")

            self.send_response(200)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(resp_bytes)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(resp_bytes)
            return

        # 4. Static Uploads (Snapshots)
        if self.path.startswith("/uploads/"):
            clean_path = self.path.split("?")[0]
            rel_path = clean_path[len("/uploads/"):].lstrip("/").replace("/", os.sep)
            file_path = os.path.join(UPLOADS_DIR, rel_path)
            if os.path.exists(file_path) and os.path.isfile(file_path):
                try:
                    with open(file_path, "rb") as f:
                        img_data = f.read()
                    self.send_response(200)
                    self.send_cors_headers()
                    self.send_header("Content-Type", "image/jpeg")
                    self.send_header("Content-Length", str(len(img_data)))
                    self.send_header("Cache-Control", "public, max-age=86400")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(img_data)
                    return
                except Exception as e:
                    print(f"[ERROR] Serving snapshot {file_path}: {e}")
                    self.send_response(500)
                    self.end_headers()
                    return
            else:
                self.send_response(404)
                self.end_headers()
                return

        # 5. Static Public Dashboard Files
        target_path = self.path.split("?")[0]
        if target_path in ["", "/"]:
            target_path = "/index.html"
        local_file = os.path.join(PUBLIC_DIR, target_path.lstrip("/").replace("/", os.sep))
        if os.path.exists(local_file) and os.path.isfile(local_file):
            content_type = "text/html"
            if local_file.endswith(".css"): content_type = "text/css"
            elif local_file.endswith(".js"): content_type = "application/javascript"
            elif local_file.endswith(".png"): content_type = "image/png"
            elif local_file.endswith(".jpg"): content_type = "image/jpeg"

            try:
                with open(local_file, "rb") as f:
                    file_data = f.read()
                self.send_response(200)
                self.send_cors_headers()
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(file_data)))
                self.end_headers()
                self.wfile.write(file_data)
                return
            except Exception:
                pass

        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        global LAST_ESP32_IP
        LAST_ESP32_IP = self.client_address[0]
        if self.path == "/api/v1/alerts":
            content_type = self.headers.get("Content-Type", "")
            content_length = int(self.headers.get("Content-Length", 0))

            if not "multipart/form-data" in content_type:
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

            # Parse multipart chunks
            delimiter = f"--{boundary}".encode()
            parts = raw_data.split(delimiter)

            metadata_dict = {}
            jpeg_bytes = None

            for part in parts:
                if not part or part == b"--\r\n" or part == b"--":
                    continue
                headers_part, _, body = part.partition(b"\r\n\r\n")
                body = body.rstrip(b"\r\n")
                headers_str = headers_part.decode("latin1")

                if 'name="metadata"' in headers_str:
                    try:
                        metadata_dict = json.loads(body.decode("utf-8"))
                    except Exception:
                        pass
                elif 'name="snapshot"' in headers_str or 'filename=' in headers_str:
                    jpeg_bytes = body

            raw_device_id = metadata_dict.get("device_id", "Unit 1")
            device_id = "Unit 1" if (not raw_device_id or "esp32" in str(raw_device_id).lower()) else raw_device_id
            metadata_dict["device_id"] = device_id
            label = str(metadata_dict.get("label", "HUMAN")).upper()
            confidence = float(metadata_dict.get("confidence", 0.90))
            vision_mode = str(metadata_dict.get("vision_mode", "DAY")).upper()

            timestamp_str = datetime.utcnow().strftime("%Y%m%d_%H%M%S")
            filename = f"snapshot_{timestamp_str}_{int(time.time()*1000)%10000}.jpg"
            snapshot_path = os.path.join(SNAPSHOTS_DIR, filename)

            # 1. Local backup
            if jpeg_bytes:
                with open(snapshot_path, "wb") as f:
                    f.write(jpeg_bytes)

            # 2. Firebase Cloud Storage upload (if enabled)
            cloud_snapshot_url = None
            if firebase_mgr.initialized and jpeg_bytes:
                cloud_snapshot_url = firebase_mgr.upload_snapshot(jpeg_bytes, filename)
                if cloud_snapshot_url:
                    print(f"[FIREBASE] ☁️ Uploaded snapshot to Cloud Storage: {cloud_snapshot_url}")

            base_url = get_effective_base_url(self.headers)
            snapshot_url = cloud_snapshot_url if cloud_snapshot_url else f"{base_url}/uploads/snapshots/{filename}"

            alerts = load_alerts()
            new_id = (max([a.get("id", 0) for a in alerts]) + 1) if alerts else 1

            record = {
                "id": new_id,
                "device_id": device_id,
                "label": label,
                "confidence": confidence,
                "vision_mode": vision_mode,
                "snapshot_path": snapshot_path,
                "snapshot_url": snapshot_url,
                "created_at": datetime.utcnow().isoformat() + "Z"
            }

            alerts.insert(0, record)
            save_alerts(alerts)

            # 3. Write to Cloud Firestore & send FCM push (if enabled)
            fcm_result = None
            if firebase_mgr.initialized:
                firebase_mgr.save_firestore_record(f"alert_{new_id}", metadata_dict, snapshot_url)
                fcm_result = firebase_mgr.send_fcm_notification(f"alert_{new_id}", metadata_dict, snapshot_url)

            print(f"[ALERT INGESTED] #{new_id} | {label} ({(confidence*100):.1f}%) | Node: {device_id} | Mode: {vision_mode}")

            # Broadcast to SSE clients
            sse_payload = f"data: {json.dumps({'type':'NEW_ALERT', 'alert': record})}\n\n".encode()
            with sse_lock:
                dead_clients = []
                for client in sse_clients:
                    try:
                        client.write(sse_payload)
                        client.flush()
                    except Exception:
                        dead_clients.append(client)
                for d in dead_clients:
                    if d in sse_clients: sse_clients.remove(d)

            self.send_response(201)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            resp = {
                "success": True,
                "alert": record,
                "fcm": {"success": bool(fcm_result), "fcm_id": str(fcm_result) if fcm_result else "simulated"}
            }
            self.wfile.write(json.dumps(resp).encode())
            return

        self.send_response(404)
        self.end_headers()

    def do_DELETE(self):
        if self.path.startswith("/api/v1/alerts/"):
            try:
                alert_id = int(self.path.split("/")[-1])
                alerts = load_alerts()
                alerts = [a for a in alerts if a.get("id") != alert_id]
                save_alerts(alerts)
                self.send_response(200)
                self.send_cors_headers()
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(json.dumps({"success": True}).encode())
                return
            except Exception:
                pass
        elif self.path == "/api/v1/alerts":
            save_alerts([])
            self.send_response(200)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps({"success": True, "cleared": True}).encode())
            return

        self.send_response(404)
        self.end_headers()

def run_server(public_url=None):
    global GLOBAL_PUBLIC_URL
    if public_url:
        GLOBAL_PUBLIC_URL = public_url.strip().rstrip("/")

    socketserver.TCPServer.allow_reuse_address = True
    server_ip = get_server_ip()
    with socketserver.ThreadingTCPServer(("0.0.0.0", PORT), VisionGuardHandler) as httpd:
        print("================================================================")
        print(f"[SERVER] 🚀 VisionGuard AI Universal Backend Server running!")
        print(f"[SERVER] 👉 Port:             {PORT}")
        print(f"[SERVER] 👉 Local Wi-Fi URL:  http://{server_ip}:{PORT}")
        if GLOBAL_PUBLIC_URL:
            print(f"[SERVER] 🌐 Universal Cloud:  {GLOBAL_PUBLIC_URL}")
        print(f"[SERVER] 👉 Web Monitor:      http://localhost:{PORT}")
        print(f"[SERVER] 🔥 Firebase:         {'Active (Cloud Connected)' if firebase_mgr.initialized else 'Ready (Simulation / Local Backup Mode)'}")
        print("================================================================")
        httpd.serve_forever()

if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="VisionGuard AI Universal Backend Server")
    parser.add_argument("--public-url", type=str, default="", help="Universal Cloud Tunnel / Public URL")
    args = parser.parse_args()

    pub = args.public_url or GLOBAL_PUBLIC_URL
    run_server(public_url=pub)
