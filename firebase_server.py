#!/usr/bin/env python3
"""
================================================================================
VisionGuard AI - Dedicated Firebase Cloud Server (Python)
================================================================================
Connects the ESP32-S3 Edge-AI Vision Guard directly to Google Firebase Cloud:
  1. Ingests real-time detection snapshots (JPEG + metadata) from ESP32-S3.
  2. Uploads snapshots to Firebase Cloud Storage (Permanent CDN links).
  3. Writes detection records to Cloud Firestore (Real-time database).
  4. Broadcasts FCM Push Notifications to topic 'security_alerts'.
================================================================================
"""

import os
import sys

_PYLIBS_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pylibs")
if os.path.isdir(_PYLIBS_DIR) and _PYLIBS_DIR not in sys.path:
    sys.path.insert(0, _PYLIBS_DIR)

import io
import json
import time
import re
import socket
import hashlib
import threading
import argparse
import http.server
import socketserver
from urllib.parse import urlparse, parse_qs
from datetime import datetime, timedelta, timezone

IST = timezone(timedelta(hours=5, minutes=30))

try:
    import numpy as np
    import onnxruntime as ort
    from PIL import Image
    _CLOUD_AI_DEPS_OK = True
except Exception as _cloud_imp_err:
    _CLOUD_AI_DEPS_OK = False
    _CLOUD_AI_IMP_ERR = str(_cloud_imp_err)

# Windows Console UTF-8 Fix
if sys.platform.startswith("win"):
    try:
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    except Exception:
        pass

CONFIG_FILE = "firebase_config.json"
DEFAULT_CONFIG = {
    "server": {
        "host": "0.0.0.0",
        "port": 5000,
        "save_local_backup": True,
        "local_backup_dir": "saved_snapshots"
    },
    "firebase": {
        "service_account_key": "./serviceAccountKey.json",
        "storage_bucket": "YOUR_PROJECT_ID.appspot.com",
        "fcm_topic": "security_alerts",
        "firestore_collection": "alerts"
    },
    "access_control": {
        "enabled": True,
        "keys_collection": "authorized_keys",
        "devices_collection": "authorized_devices",
        "local_devices_file": "authorized_devices.json",
        "fallback_keys": [
            {"key": "VG-ADMIN-2026", "label": "Admin", "role": "admin", "active": True}
        ]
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
# FIREBASE CLOUD INTEGRATION (Storage + Firestore + FCM)
# ==============================================================================
class FirebaseCloudManager:
    def __init__(self, key_path, bucket_name, fcm_topic="security_alerts", collection="alerts", access_config=None):
        self.key_path = key_path
        self.bucket_name = bucket_name
        self.fcm_topic = fcm_topic
        self.collection_name = collection
        self.access_config = access_config or {}
        self.access_enabled = bool(self.access_config.get("enabled", True))
        self.keys_collection = self.access_config.get("keys_collection", "authorized_keys")
        self.devices_collection = self.access_config.get("devices_collection", "authorized_devices")
        self.local_devices_file = self.access_config.get("local_devices_file", "authorized_devices.json")
        self.local_device_cfg_file = self.access_config.get("local_device_config_file", "device_config.json")
        self.fallback_keys = {
            str(item.get("key", "")).strip(): item
            for item in self.access_config.get("fallback_keys", [])
            if item.get("key")
        }
        self._devices_lock = threading.Lock()
        self.initialized = False
        self.init_error = None
        self.storage_bucket = None
        self.firestore_db = None
        self.recent_alerts_cache = []
        self.snapshot_mem_cache = {}
        self._init_firebase()

    def _init_firebase(self):
        try:
            import firebase_admin
            from firebase_admin import credentials, firestore, storage

            env_sa_json = os.environ.get("FIREBASE_SERVICE_ACCOUNT_JSON", "").strip()
            secret_file_path = "/etc/secrets/serviceAccountKey.json"
            if env_sa_json:
                sa_dict = json.loads(env_sa_json, strict=False)
                if "private_key" in sa_dict and isinstance(sa_dict["private_key"], str):
                    sa_dict["private_key"] = sa_dict["private_key"].replace("\\n", "\n")
                cred = credentials.Certificate(sa_dict)
            elif os.path.exists(secret_file_path):
                cred = credentials.Certificate(secret_file_path)
            else:
                if not os.path.exists(self.key_path):
                    self.init_error = f"Service account key not found at {self.key_path}"
                    print("--------------------------------------------------------------------------------")
                    print(f"[FIREBASE] NOTICE: Service account key not found at: '{self.key_path}'")
                    print("[FIREBASE] Running in SIMULATION MODE.")
                    print("           To connect your real Firebase Cloud:")
                    print("           1. Open Firebase Console -> Project Settings -> Service Accounts")
                    print("           2. Click 'Generate new private key'")
                    print(f"           3. Save the JSON file as '{self.key_path}'")
                    print("--------------------------------------------------------------------------------")
                    return
                cred = credentials.Certificate(self.key_path)

            firebase_admin.initialize_app(cred, {
                'storageBucket': self.bucket_name
            })
            self.storage_bucket = storage.bucket()
            self.firestore_db = firestore.client()
            self.initialized = True
            print("================================================================")
            print("🔥 [FIREBASE] Successfully connected to Firebase Cloud Server!")
            print(f"   Bucket:     gs://{self.bucket_name}")
            print(f"   Firestore:  Collection '{self.collection_name}'")
            print(f"   FCM Topic:  '{self.fcm_topic}'")
            print("================================================================")
        except ImportError as e:
            self.init_error = f"firebase-admin not installed: {e}"
            print("--------------------------------------------------------------------------------")
            print("[FIREBASE] 'firebase-admin' library not installed.")
            print("           Run: pip install firebase-admin")
            print("           Operating in simulated mode until installed.")
            print("--------------------------------------------------------------------------------")
        except Exception as e:
            self.init_error = str(e)
            print(f"[FIREBASE] Initialization error: {e}")

    def upload_snapshot(self, photo_bytes, filename):
        """
        Uploads JPEG buffer to Firebase Cloud Storage and returns public URL.
        Always caches locally so /snapshots/<filename> works even if Storage bucket is disabled.
        """
        if photo_bytes:
            self.snapshot_mem_cache[filename] = photo_bytes
            if len(self.snapshot_mem_cache) > 50:
                oldest = next(iter(self.snapshot_mem_cache))
                del self.snapshot_mem_cache[oldest]

        if not self.initialized or not self.storage_bucket:
            return f"/snapshots/{filename}"

        try:
            blob = self.storage_bucket.blob(f"snapshots/{filename}")
            blob.upload_from_string(photo_bytes, content_type="image/jpeg")
            blob.make_public()
            return blob.public_url
        except Exception as e:
            print(f"[FIREBASE STORAGE ERROR] {e}")
            return f"/snapshots/{filename}"

    def save_firestore_record(self, alert_id, metadata, snapshot_url):
        """
        Writes detection record to Cloud Firestore and local in-memory cache.
        """
        raw_dev = metadata.get("device_id", "Unit 1")
        dev_id = "Unit 1" if (not raw_dev or "esp32" in str(raw_dev).lower()) else raw_dev
        numeric_id = int(time.time() * 1000)
        created_ist = datetime.now(IST).strftime("%Y-%m-%d %H:%M:%S IST")

        clean_record = {
            "id": numeric_id,
            "alert_id": alert_id,
            "device_id": dev_id,
            "label": metadata.get("label", "TARGET").upper(),
            "confidence": float(metadata.get("confidence", 0.90)),
            "vision_mode": metadata.get("vision_mode", "DAY").upper(),
            "snapshot_url": snapshot_url,
            "created_at": created_ist,
        }
        self.recent_alerts_cache.insert(0, clean_record)
        self.recent_alerts_cache = self.recent_alerts_cache[:50]

        if not self.initialized or not self.firestore_db:
            return alert_id

        try:
            from firebase_admin import firestore
            doc_ref = self.firestore_db.collection(self.collection_name).document(alert_id)
            doc_data = dict(clean_record)
            doc_data["timestamp"] = firestore.SERVER_TIMESTAMP
            doc_ref.set(doc_data)
            return doc_ref.id
        except Exception as e:
            print(f"[FIRESTORE ERROR] {e}")
            return alert_id

    def _load_local_devices(self):
        if not os.path.exists(self.local_devices_file):
            return {}
        try:
            with open(self.local_devices_file, "r", encoding="utf-8") as f:
                data = json.load(f)
                return data if isinstance(data, dict) else {}
        except Exception:
            return {}

    def _save_local_devices(self, devices_dict):
        try:
            with open(self.local_devices_file, "w", encoding="utf-8") as f:
                json.dump(devices_dict, f, indent=2)
        except Exception as e:
            print(f"[ACCESS-CONTROL] Failed to save local devices cache: {e}")

    def get_key_info(self, access_key):
        """
        Validates an access key against Firestore 'authorized_keys' first,
        then falls back to 'fallback_keys' in firebase_config.json.
        Returns (is_valid: bool, label: str, role: str).
        """
        if not self.access_enabled:
            return True, "Open Access", "admin"

        key = (access_key or "").strip()
        if not key:
            return False, "", "user"

        if self.initialized and self.firestore_db:
            try:
                doc = self.firestore_db.collection(self.keys_collection).document(key).get()
                if doc.exists:
                    data = doc.to_dict() or {}
                    if bool(data.get("active", False)):
                        lbl = str(data.get("label", "Authorized User"))
                        role = str(data.get("role", "")).strip().lower()
                        if role not in ("admin", "user"):
                            role = "admin" if (lbl.lower() == "admin" or key.upper().startswith("VG-ADMIN")) else "user"
                        return True, lbl, role
                    return False, "", "user"
            except Exception as e:
                print(f"[ACCESS-CONTROL] Firestore key lookup error: {e}")

        fb_entry = self.fallback_keys.get(key)
        if fb_entry and bool(fb_entry.get("active", False)):
            lbl = str(fb_entry.get("label", "Authorized User"))
            role = str(fb_entry.get("role", "")).strip().lower()
            if role not in ("admin", "user"):
                role = "admin" if (lbl.lower() == "admin" or key.upper().startswith("VG-ADMIN")) else "user"
            return True, lbl, role

        return False, "", "user"

    def is_key_valid(self, access_key):
        valid, label, _ = self.get_key_info(access_key)
        return valid, label

    def register_device_token(self, access_key, fcm_token="", device_name=""):
        """
        Verifies access_key and whitelists the device's FCM token for targeted notifications.
        """
        valid, label, role = self.get_key_info(access_key)
        if not valid:
            return False, "Invalid or revoked access key", "user"

        token = (fcm_token or "").strip()
        if token:
            token_id = hashlib.sha256(token.encode("utf-8")).hexdigest()[:24]
            record = {
                "token": token,
                "access_key": access_key.strip(),
                "label": label,
                "device_name": (device_name or "").strip(),
                "active": True,
                "updated_at": datetime.utcnow().isoformat() + "Z",
            }
            with self._devices_lock:
                devices = self._load_local_devices()
                devices[token_id] = record
                self._save_local_devices(devices)

            if self.initialized and self.firestore_db:
                try:
                    self.firestore_db.collection(self.devices_collection).document(token_id).set(record)
                except Exception as e:
                    print(f"[ACCESS-CONTROL] Firestore device register error: {e}")

        return True, label, role

    def unregister_device_token(self, access_key="", fcm_token=""):
        """
        Removes/deactivates an FCM token when a user logs out or locks the app.
        """
        token = (fcm_token or "").strip()
        key = (access_key or "").strip()
        if not token and not key:
            return

        token_id = hashlib.sha256(token.encode("utf-8")).hexdigest()[:24] if token else None
        with self._devices_lock:
            devices = self._load_local_devices()
            changed = False
            if token_id and token_id in devices:
                del devices[token_id]
                changed = True
            elif key:
                to_del = [k for k, v in devices.items() if v.get("access_key") == key and (not token or v.get("token") == token)]
                for k in to_del:
                    del devices[k]
                    changed = True
            if changed:
                self._save_local_devices(devices)

        if self.initialized and self.firestore_db and token_id:
            try:
                self.firestore_db.collection(self.devices_collection).document(token_id).delete()
            except Exception as e:
                print(f"[ACCESS-CONTROL] Firestore device unregister error: {e}")

    def get_authorized_tokens(self):
        """
        Returns deduplicated list of active FCM tokens whose access keys are still active.
        """
        records = []
        if self.initialized and self.firestore_db:
            try:
                docs = self.firestore_db.collection(self.devices_collection).where("active", "==", True).stream()
                for d in docs:
                    records.append(d.to_dict() or {})
            except Exception as e:
                print(f"[ACCESS-CONTROL] Firestore token query error: {e}")

        with self._devices_lock:
            local_map = self._load_local_devices()
            records.extend(local_map.values())

        valid_tokens = []
        seen = set()
        for rec in records:
            if not rec.get("active", True):
                continue
            tok = (rec.get("token") or "").strip()
            key = (rec.get("access_key") or "").strip()
            if not tok or tok in seen:
                continue
            ok, _ = self.is_key_valid(key)
            if ok:
                seen.add(tok)
                valid_tokens.append(tok)
        return valid_tokens

    def _default_device_config(self, device_id="Unit 1"):
        return {
            "device_id": device_id,
            "switch_mode": "manual",
            "manual_vision": "day",
            "night_start": "18:30",
            "night_end": "06:00",
            "ldr_dark_high": True,
            "ldr_samples": 50,
            "ldr_threshold": 2000,
            "night_cam_ip": "192.168.4.2",
            "threshold": 50,
            "scan_mode": "continuous",
            "wifi_ssid": "",
            "wifi_password": "",
            "version": 1,
            "updated_at": datetime.utcnow().isoformat() + "Z",
        }

    def get_device_config(self, device_id="Unit 1"):
        dev_id = (device_id or "Unit 1").strip() or "Unit 1"
        cfg = None

        if self.initialized and self.firestore_db:
            try:
                doc = self.firestore_db.collection("device_config").document(dev_id).get()
                if doc.exists:
                    cfg = doc.to_dict() or {}
            except Exception as e:
                print(f"[DEVICE-CONFIG] Firestore read error: {e}")

        if cfg is None and os.path.exists(self.local_device_cfg_file):
            try:
                with open(self.local_device_cfg_file, "r", encoding="utf-8") as f:
                    all_cfg = json.load(f)
                    if isinstance(all_cfg, dict) and dev_id in all_cfg:
                        cfg = all_cfg[dev_id]
            except Exception:
                pass

        if not isinstance(cfg, dict):
            cfg = self._default_device_config(dev_id)

        merged = self._default_device_config(dev_id)
        merged.update(cfg)
        # Attach current Indian Standard Time (IST) so ESP32 can run Time-Based switching without internet NTP
        now_ist = datetime.now(IST)
        merged["server_time_hhmm"] = now_ist.strftime("%H:%M")
        merged["server_epoch"] = int(time.time())
        return merged

    def update_device_config(self, device_id="Unit 1", updates=None):
        dev_id = (device_id or "Unit 1").strip() or "Unit 1"
        updates = updates or {}
        current = self.get_device_config(dev_id)

        switch_mode = str(updates.get("switch_mode", current["switch_mode"])).strip().lower()
        if switch_mode not in ("manual", "ldr", "schedule"):
            switch_mode = current["switch_mode"]

        manual_vision = str(updates.get("manual_vision", current["manual_vision"])).strip().lower()
        if manual_vision not in ("day", "night"):
            manual_vision = current["manual_vision"]

        night_start = str(updates.get("night_start", current["night_start"])).strip()
        if not re.match(r"^\d{2}:\d{2}$", night_start):
            night_start = current["night_start"]

        night_end = str(updates.get("night_end", current["night_end"])).strip()
        if not re.match(r"^\d{2}:\d{2}$", night_end):
            night_end = current["night_end"]

        ldr_dark_high = bool(updates.get("ldr_dark_high", current["ldr_dark_high"]))
        try:
            ldr_samples = max(5, min(200, int(updates.get("ldr_samples", current.get("ldr_samples", 50)))))
        except Exception:
            ldr_samples = int(current.get("ldr_samples", 50))
        try:
            ldr_threshold = max(100, min(4000, int(updates.get("ldr_threshold", current.get("ldr_threshold", 2000)))))
        except Exception:
            ldr_threshold = int(current.get("ldr_threshold", 2000))
        night_cam_ip = str(updates.get("night_cam_ip", current["night_cam_ip"])).strip() or current["night_cam_ip"]
        try:
            threshold = max(20, min(90, int(updates.get("threshold", current["threshold"]))))
        except Exception:
            threshold = current["threshold"]

        scan_mode = str(updates.get("scan_mode", current.get("scan_mode", "continuous"))).strip().lower()
        if scan_mode not in ("continuous", "on_demand"):
            scan_mode = current.get("scan_mode", "continuous")

        wifi_ssid = str(updates.get("wifi_ssid", current.get("wifi_ssid", ""))).strip()
        wifi_password = str(updates.get("wifi_password", "")).strip()
        if not wifi_password:
            wifi_password = str(current.get("wifi_password", ""))

        new_cfg = {
            "device_id": dev_id,
            "switch_mode": switch_mode,
            "manual_vision": manual_vision,
            "night_start": night_start,
            "night_end": night_end,
            "ldr_dark_high": ldr_dark_high,
            "ldr_samples": ldr_samples,
            "ldr_threshold": ldr_threshold,
            "night_cam_ip": night_cam_ip,
            "threshold": threshold,
            "scan_mode": scan_mode,
            "wifi_ssid": wifi_ssid,
            "wifi_password": wifi_password,
            "version": int(current.get("version", 1)) + 1,
            "updated_at": datetime.utcnow().isoformat() + "Z",
        }

        with self._devices_lock:
            all_cfg = {}
            if os.path.exists(self.local_device_cfg_file):
                try:
                    with open(self.local_device_cfg_file, "r", encoding="utf-8") as f:
                        loaded = json.load(f)
                        if isinstance(loaded, dict):
                            all_cfg = loaded
                except Exception:
                    pass
            all_cfg[dev_id] = new_cfg
            try:
                with open(self.local_device_cfg_file, "w", encoding="utf-8") as f:
                    json.dump(all_cfg, f, indent=2)
            except Exception as e:
                print(f"[DEVICE-CONFIG] Local save error: {e}")

        if self.initialized and self.firestore_db:
            try:
                self.firestore_db.collection("device_config").document(dev_id).set(new_cfg)
            except Exception as e:
                print(f"[DEVICE-CONFIG] Firestore save error: {e}")

        now_ist = datetime.now(IST)
        new_cfg["server_time_hhmm"] = now_ist.strftime("%H:%M")
        new_cfg["server_epoch"] = int(time.time())
        return new_cfg

    def send_fcm_notification(self, alert_id, metadata, snapshot_url):
        """
        Sends FCM Push Notification ONLY to authorized device tokens (when access_control is enabled),
        or falls back to topic broadcast if access_control is disabled.
        """
        label = metadata.get("label", "TARGET").upper()
        confidence = float(metadata.get("confidence", 0.90))
        raw_dev = metadata.get("device_id", "Unit 1")
        device_id = "Unit 1" if (not raw_dev or "esp32" in str(raw_dev).lower()) else raw_dev
        vision_mode = metadata.get("vision_mode", "DAY").upper()

        title = f"🚨 Unit 1: {label} Detected!"
        body = f"Alert from {device_id} | Confidence: {int(confidence * 100)}% ({vision_mode} Mode)"

        data_payload = {
            "alert_id": alert_id,
            "label": label,
            "confidence": str(confidence),
            "device_id": device_id,
            "vision_mode": vision_mode,
            "snapshot_url": snapshot_url,
            "timestamp": datetime.now(IST).strftime("%Y-%m-%d %H:%M:%S IST")
        }

        if self.access_enabled:
            tokens = self.get_authorized_tokens()
            if not tokens:
                print("[FCM] No authorized device tokens registered; skipping notification.")
                return "no_authorized_devices"

            if not self.initialized:
                print(f"[FCM-SIMULATION] Targeted push to {len(tokens)} authorized device(s)")
                print(f"                 Title: {title}")
                print(f"                 Image: {snapshot_url}")
                return f"simulated_multicast_{len(tokens)}"

            try:
                from firebase_admin import messaging
                multicast_msg = messaging.MulticastMessage(
                    tokens=tokens,
                    notification=messaging.Notification(
                        title=title,
                        body=body,
                        image=snapshot_url
                    ),
                    data=data_payload,
                    android=messaging.AndroidConfig(
                        priority="high",
                        notification=messaging.AndroidNotification(
                            channel_id="security_alerts_channel_v2",
                            image=snapshot_url,
                            sound="default",
                            default_sound=True,
                            default_vibrate_timings=True
                        )
                    )
                )
                batch_resp = messaging.send_each_for_multicast(multicast_msg)
                print(f"[FCM] Targeted multicast sent: {batch_resp.success_count}/{len(tokens)} succeeded.")
                for idx, resp in enumerate(batch_resp.responses):
                    if not resp.success:
                        err_str = str(resp.exception or "")
                        if "Requested entity was not found" in err_str or "not-registered" in err_str.lower():
                            self.unregister_device_token(fcm_token=tokens[idx])
                return f"multicast_{batch_resp.success_count}_of_{len(tokens)}"
            except Exception as e:
                print(f"[FCM ERROR] {e}")
                return None

        if not self.initialized:
            print(f"[FCM-SIMULATION] Broadcast triggered for topic: '{self.fcm_topic}'")
            print(f"                 Title: {title}")
            print(f"                 Image: {snapshot_url}")
            return "simulated_message_id"

        try:
            from firebase_admin import messaging
            message = messaging.Message(
                topic=self.fcm_topic,
                notification=messaging.Notification(
                    title=title,
                    body=body,
                    image=snapshot_url
                ),
                data=data_payload,
                android=messaging.AndroidConfig(
                    priority="high",
                    notification=messaging.AndroidNotification(
                        channel_id="security_alerts_channel_v2",
                        image=snapshot_url,
                        sound="default",
                        default_sound=True,
                        default_vibrate_timings=True
                    )
                )
            )
            response = messaging.send(message)
            print(f"[FCM] Broadcast sent to '{self.fcm_topic}'. ID: {response}")
            return response
        except Exception as e:
            print(f"[FCM ERROR] {e}")
            return None

    def get_recent_alerts(self, limit=50):
        """
        Queries Firestore for latest alerts (JSON-safe), falling back to recent_alerts_cache.
        """
        if self.initialized and self.firestore_db:
            try:
                from firebase_admin import firestore
                docs = self.firestore_db.collection(self.collection_name)\
                    .order_by("created_at", direction=firestore.Query.DESCENDING)\
                    .limit(limit)\
                    .stream()

                results = []
                for idx, d in enumerate(docs):
                    item = d.to_dict() or {}
                    item.pop("timestamp", None)
                    if "id" not in item:
                        item["id"] = int(time.time() * 1000) - idx
                    results.append(item)
                if results:
                    return results
            except Exception as e:
                print(f"[FIRESTORE QUERY ERROR] {e}")

        return self.recent_alerts_cache[:limit]

    def delete_alerts(self, alert_id=None, backup_dir="saved_snapshots"):
        """
        Deletes a specific alert (by id) or all alerts from memory cache, local backup, Firestore, and Storage.
        """
        deleted_count = 0
        b_dir = backup_dir or "saved_snapshots"

        if alert_id is not None:
            remaining = []
            for item in self.recent_alerts_cache:
                if str(item.get("id", "")) == str(alert_id):
                    deleted_count += 1
                    snap_url = str(item.get("snapshot_url", ""))
                    fname = os.path.basename(snap_url.split("?")[0]) if snap_url else ""
                    if fname:
                        self.snapshot_mem_cache.pop(fname, None)
                        local_path = os.path.join(b_dir, fname)
                        if os.path.exists(local_path):
                            try:
                                os.remove(local_path)
                            except Exception:
                                pass
                        if self.initialized and self.storage_bucket:
                            try:
                                self.storage_bucket.blob(f"snapshots/{fname}").delete()
                            except Exception:
                                pass
                else:
                    remaining.append(item)
            self.recent_alerts_cache = remaining

            if self.initialized and self.firestore_db:
                try:
                    for doc in self.firestore_db.collection(self.collection_name).where("id", "==", alert_id).stream():
                        doc.reference.delete()
                except Exception as e:
                    print(f"[FIRESTORE DELETE ERROR] {e}")
        else:
            deleted_count = len(self.recent_alerts_cache)
            self.recent_alerts_cache.clear()
            self.snapshot_mem_cache.clear()
            if os.path.isdir(b_dir):
                for fname in os.listdir(b_dir):
                    if fname.lower().endswith((".jpg", ".jpeg", ".png")):
                        try:
                            os.remove(os.path.join(b_dir, fname))
                        except Exception:
                            pass
            if self.initialized and self.firestore_db:
                try:
                    for doc in self.firestore_db.collection(self.collection_name).stream():
                        doc.reference.delete()
                        deleted_count += 1
                except Exception as e:
                    print(f"[FIRESTORE CLEAR ERROR] {e}")
            if self.initialized and self.storage_bucket:
                try:
                    for blob in self.storage_bucket.list_blobs(prefix="snapshots/"):
                        blob.delete()
                except Exception as e:
                    print(f"[STORAGE CLEAR ERROR] {e}")

        return deleted_count

# ==============================================================================
# HTTP INGESTION SERVER (Receives from ESP32-S3)
# ==============================================================================
class FirebaseEdgeAIHandler(http.server.BaseHTTPRequestHandler):
    def send_cors_headers(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type, X-Access-Key, Bypass-Tunnel-Reminder")

    def _send_json(self, status_code, payload):
        self.send_response(status_code)
        self.send_cors_headers()
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps(payload).encode("utf-8"))

    def _extract_access_key(self):
        hdr_key = (self.headers.get("X-Access-Key") or "").strip()
        if hdr_key:
            return hdr_key
        qs = parse_qs(urlparse(self.path).query)
        return (qs.get("access_key", [""])[0] or "").strip()

    def do_OPTIONS(self):
        self.send_response(200)
        self.send_cors_headers()
        self.end_headers()

    def do_DELETE(self):
        if self.path.startswith("/api/v1/alerts"):
            if self.server.firebase.access_enabled:
                key = self._extract_access_key()
                valid, _, role = self.server.firebase.get_key_info(key)
                if not valid:
                    self._send_json(401, {"success": False, "error": "Unauthorized: invalid or missing access key"})
                    return
                if str(role or "user").lower() != "admin":
                    self._send_json(403, {"success": False, "error": "Forbidden: admin access key required"})
                    return

            qs = parse_qs(urlparse(self.path).query)
            id_str = (qs.get("id", [""])[0] or "").strip()
            clear_all = (qs.get("all", [""])[0] or "").strip().lower() == "true"

            try:
                b_dir = self.server.config.get("server", {}).get("local_backup_dir", "saved_snapshots")
                if clear_all:
                    count = self.server.firebase.delete_alerts(alert_id=None, backup_dir=b_dir)
                    self._send_json(200, {"success": True, "deleted": count, "mode": "all"})
                elif id_str:
                    try:
                        alert_id = int(id_str)
                    except ValueError:
                        alert_id = id_str
                    count = self.server.firebase.delete_alerts(alert_id=alert_id, backup_dir=b_dir)
                    self._send_json(200, {"success": True, "deleted": count, "id": id_str})
                else:
                    self._send_json(400, {"success": False, "error": "Provide ?id=<alert_id> or ?all=true"})
            except Exception as e:
                self._send_json(500, {"success": False, "error": str(e)})
            return

        self.send_response(404)
        self.end_headers()

    def do_GET(self):
        if self.path == "/" or self.path == "/api/v1/health":
            status = {
                "status": "online",
                "backend": "Firebase Cloud Server",
                "firebase_connected": self.server.firebase.initialized,
                "firebase_error": self.server.firebase.init_error,
                "access_control_enabled": self.server.firebase.access_enabled,
                "storage_bucket": self.server.firebase.bucket_name,
                "fcm_topic": self.server.firebase.fcm_topic,
                "timestamp": datetime.now(IST).strftime("%Y-%m-%d %H:%M:%S IST")
            }
            self._send_json(200, status)
            return

        # Alerts feed from Firestore (protected by Access Key when enabled)
        if self.path.startswith("/api/v1/alerts"):
            if self.server.firebase.access_enabled:
                key = self._extract_access_key()
                valid, _ = self.server.firebase.is_key_valid(key)
                if not valid:
                    self._send_json(401, {"success": False, "error": "Unauthorized: invalid or missing access key"})
                    return

            alerts = self.server.firebase.get_recent_alerts(limit=50)
            resp = {
                "success": True,
                "total": len(alerts),
                "source": "Firebase Firestore",
                "alerts": alerts
            }
            self._send_json(200, resp)
            return

        if self.path.startswith("/snapshots/"):
            fname = os.path.basename(urlparse(self.path).path)
            img_bytes = self.server.firebase.snapshot_mem_cache.get(fname)
            if not img_bytes:
                b_dir = self.server.config.get("server", {}).get("local_backup_dir", "saved_snapshots")
                local_path = os.path.join(b_dir, fname)
                if os.path.exists(local_path):
                    with open(local_path, "rb") as f:
                        img_bytes = f.read()
            if img_bytes:
                self.send_response(200)
                self.send_cors_headers()
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Content-Length", str(len(img_bytes)))
                self.end_headers()
                self.wfile.write(img_bytes)
            else:
                self.send_response(404)
                self.end_headers()
            return

        if self.path.startswith("/api/v1/device/config"):
            qs = parse_qs(urlparse(self.path).query)
            dev_id = (qs.get("device_id", ["Unit 1"])[0] or "Unit 1").strip()
            cfg = self.server.firebase.get_device_config(dev_id)
            self._send_json(200, {"success": True, "config": cfg})
            return

        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        if self.path == "/api/v1/auth/verify":
            content_length = int(self.headers.get("Content-Length", 0))
            raw_body = self.rfile.read(content_length) if content_length > 0 else b"{}"
            try:
                body = json.loads(raw_body.decode("utf-8", errors="ignore"))
            except Exception:
                body = {}
            access_key = str(body.get("access_key", "")).strip()
            fcm_token = str(body.get("fcm_token", "")).strip()
            device_name = str(body.get("device_name", "")).strip()

            ok, info, role = self.server.firebase.register_device_token(access_key, fcm_token, device_name)
            if ok:
                self._send_json(200, {"success": True, "authorized": True, "label": info, "role": role})
            else:
                self._send_json(401, {"success": False, "authorized": False, "error": info})
            return

        if self.path == "/api/v1/auth/logout":
            content_length = int(self.headers.get("Content-Length", 0))
            raw_body = self.rfile.read(content_length) if content_length > 0 else b"{}"
            try:
                body = json.loads(raw_body.decode("utf-8", errors="ignore"))
            except Exception:
                body = {}
            access_key = str(body.get("access_key", "") or self._extract_access_key()).strip()
            fcm_token = str(body.get("fcm_token", "")).strip()
            self.server.firebase.unregister_device_token(access_key=access_key, fcm_token=fcm_token)
            self._send_json(200, {"success": True})
            return

        if self.path == "/api/v1/device/config":
            if self.server.firebase.access_enabled:
                key = self._extract_access_key()
                valid, _, role = self.server.firebase.get_key_info(key)
                if not valid:
                    self._send_json(401, {"success": False, "error": "Unauthorized: invalid or missing access key"})
                    return
                if role != "admin":
                    self._send_json(403, {"success": False, "error": "Admin key required to modify ESP32 settings"})
                    return
            content_length = int(self.headers.get("Content-Length", 0))
            raw_body = self.rfile.read(content_length) if content_length > 0 else b"{}"
            try:
                body = json.loads(raw_body.decode("utf-8", errors="ignore"))
            except Exception:
                body = {}
            dev_id = str(body.get("device_id", "Unit 1")).strip() or "Unit 1"
            updated = self.server.firebase.update_device_config(dev_id, body)
            print(f"[DEVICE-CONFIG] Updated {dev_id}: mode={updated['switch_mode']} manual={updated['manual_vision']} ({updated['night_start']}->{updated['night_end']}) v{updated['version']}")
            self._send_json(200, {"success": True, "config": updated})
            return

        if self.path == "/api/v1/alerts":
            content_type = self.headers.get("Content-Type", "")
            content_length = int(self.headers.get("Content-Length", 0))

            if "multipart/form-data" not in content_type:
                self.send_response(400)
                self.end_headers()
                self.wfile.write(b"Expected multipart/form-data from ESP32-S3")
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

            timestamp_str = datetime.now(IST).strftime("%Y%m%d_%H%M%S")
            alert_id = f"alert_{timestamp_str}_{int(time.time()*1000)%10000}"
            filename = f"{alert_id}.jpg"

            print("----------------------------------------------------------------")
            print(f"🚨 [ESP32 INGESTION] {label} ({(confidence*100):.1f}%) | Node: {device_id} | Mode: {vision_mode}")

            # 0. Hybrid Cloud AI Verification (filters out false positives like bottles/chairs/fans)
            cloud_ms_val = 0
            verifier = getattr(self.server, "verifier", None)
            if verifier is not None and verifier.ready and jpeg_bytes:
                confirmed, v_label, v_conf, cloud_ms = verifier.verify_jpeg(jpeg_bytes, label)
                cloud_ms_val = cloud_ms
                if not confirmed:
                    print(f"🛡️  [CLOUD-AI] ❌ Rejected false positive (Edge={label} {(confidence*100):.1f}%) in {cloud_ms}ms")
                    self._send_json(200, {
                        "success": True,
                        "verified": False,
                        "label": "NONE",
                        "confidence": 0.0,
                        "dropped_reason": "cloud_ai_rejected_false_positive",
                        "cloud_ms": cloud_ms,
                    })
                    return
                print(f"🛡️  [CLOUD-AI] ✅ Confirmed {v_label} ({(v_conf*100):.1f}%) in {cloud_ms}ms (Edge={label})")
                label = v_label
                confidence = v_conf
                metadata_dict["label"] = v_label
                metadata_dict["confidence"] = round(v_conf, 4)
                metadata_dict["verified_by"] = "cloud_yolov8n"

            # Optional local disk backup
            if self.server.config.get("server", {}).get("save_local_backup", True) and jpeg_bytes:
                b_dir = self.server.config.get("server", {}).get("local_backup_dir", "saved_snapshots")
                os.makedirs(b_dir, exist_ok=True)
                local_path = os.path.join(b_dir, filename)
                with open(local_path, "wb") as f:
                    f.write(jpeg_bytes)

            # 1. Upload to Firebase Cloud Storage
            snapshot_url = ""
            if jpeg_bytes:
                snapshot_url = self.server.firebase.upload_snapshot(jpeg_bytes, filename)
                print(f"☁️  [FIREBASE STORAGE] Uploaded snapshot -> {snapshot_url}")

            # 2. Write to Cloud Firestore
            doc_id = self.server.firebase.save_firestore_record(alert_id, metadata_dict, snapshot_url)
            print(f"📄 [CLOUD FIRESTORE] Document written -> alerts/{doc_id}")

            # 3. Broadcast FCM Push Notification
            fcm_id = self.server.firebase.send_fcm_notification(alert_id, metadata_dict, snapshot_url)

            # Respond to ESP32-S3
            self.send_response(201)
            self.send_cors_headers()
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            resp = {
                "success": True,
                "verified": True,
                "label": label,
                "confidence": round(confidence, 4),
                "cloud_ms": cloud_ms_val,
                "alert_id": alert_id,
                "snapshot_url": snapshot_url,
                "firestore_doc": doc_id,
                "fcm_message_id": fcm_id
            }
            self.wfile.write(json.dumps(resp).encode("utf-8"))
            return

        self.send_response(404)
        self.end_headers()

# ==============================================================================
# TEST RUNNER (--test)
# ==============================================================================
def run_test(config):
    print("================================================================")
    print("🧪 VisionGuard AI: Testing Firebase Cloud Server Pipeline")
    print("================================================================")

    fb_cfg = config.get("firebase", {})
    fb_manager = FirebaseCloudManager(
        key_path=fb_cfg.get("service_account_key", "./serviceAccountKey.json"),
        bucket_name=fb_cfg.get("storage_bucket", "YOUR_PROJECT_ID.appspot.com"),
        fcm_topic=fb_cfg.get("fcm_topic", "security_alerts"),
        collection=fb_cfg.get("firestore_collection", "alerts"),
        access_config=config.get("access_control", {})
    )

    sample_img = "debug_snapshot.jpg"
    if not os.path.exists(sample_img):
        sample_img = "user_person_crop.jpg"

    if os.path.exists(sample_img):
        with open(sample_img, "rb") as f:
            test_photo = f.read()
        print(f"[TEST] Using test image '{sample_img}' ({len(test_photo)} bytes)")
    else:
        test_photo = b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\xFF\xD9"
        print("[TEST] Using synthetic JPEG buffer")

    filename = f"test_{int(time.time())}.jpg"
    print("\n1. Testing Firebase Cloud Storage upload...")
    url = fb_manager.upload_snapshot(test_photo, filename)
    print(f"   -> Snapshot URL: {url}")

    print("\n2. Testing Cloud Firestore write...")
    doc_id = fb_manager.save_firestore_record(
        alert_id=f"test_alert_{int(time.time())}",
        metadata={"label": "HUMAN", "confidence": 0.94, "device_id": "test_node", "vision_mode": "DAY"},
        snapshot_url=url
    )
    print(f"   -> Firestore Document: alerts/{doc_id}")

    print("\n3. Testing FCM Broadcast...")
    fcm_id = fb_manager.send_fcm_notification(
        alert_id=doc_id,
        metadata={"label": "HUMAN", "confidence": 0.94, "device_id": "test_node", "vision_mode": "DAY"},
        snapshot_url=url
    )
    print(f"   -> FCM Status: {fcm_id}")

    print("\n✅ Test complete!")

# ==============================================================================
# MAIN ENTRY POINT
# ==============================================================================
def start_udp_discovery_responder(http_port=5000, udp_port=5001):
    """
    Listens for ESP32-S3 / Android UDP discovery broadcasts ('VISIONGUARD_DISCOVER')
    and replies with 'VISIONGUARD_HERE:<http_port>' so clients auto-detect the PC IP.
    """
    def _loop():
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        try:
            sock.bind(("0.0.0.0", udp_port))
        except Exception as e:
            print(f"[DISCOVERY] Could not bind UDP port {udp_port}: {e}")
            return

        print(f"🛰️  Auto-Discovery:     UDP Broadcast Responder active on port {udp_port}")
        while True:
            try:
                data, addr = sock.recvfrom(256)
                msg = data.decode("utf-8", errors="ignore").strip()
                if msg == "VISIONGUARD_DISCOVER":
                    reply = f"VISIONGUARD_HERE:{http_port}".encode("utf-8")
                    sock.sendto(reply, addr)
            except Exception:
                pass

    t = threading.Thread(target=_loop, daemon=True)
    t.start()
    return t


class CloudVisionVerifier:
    """Lightweight YOLOv8n ONNX verifier for Render (fits inside 512 MB RAM)."""

    TARGET_CLASSES = {
        0: ("HUMAN", 0.50),
        16: ("DOG", 0.45),
        21: ("BEAR", 0.45),
        15: ("LEOPARD", 0.45),  # Feline fallback (refined with Edge TIGER/LEOPARD)
    }

    def __init__(self, model_path="yolov8n.onnx", img_size=416):
        self.model_path = model_path
        self.img_size = img_size
        self.session = None
        self.input_name = None
        self.ready = False
        self._lock = threading.Lock()

        if not _CLOUD_AI_DEPS_OK:
            print(f"[CLOUD-AI] Disabled (missing deps: {_CLOUD_AI_IMP_ERR})")
            return
        if not os.path.exists(model_path):
            print(f"[CLOUD-AI] Disabled (model not found: {model_path})")
            return

        try:
            opts = ort.SessionOptions()
            opts.intra_op_num_threads = 2
            opts.inter_op_num_threads = 1
            self.session = ort.InferenceSession(
                model_path, sess_options=opts, providers=["CPUExecutionProvider"]
            )
            self.input_name = self.session.get_inputs()[0].name
            self.ready = True
            print(f"🧠 [CLOUD-AI] Loaded {model_path} ({img_size}x{img_size} ONNX) successfully!")
        except Exception as e:
            print(f"[CLOUD-AI] Failed to load {model_path}: {e}")

    def verify_jpeg(self, jpeg_bytes, edge_label="HUMAN"):
        if not self.ready or not jpeg_bytes:
            return True, edge_label, 0.90, 0

        t0 = time.time()
        try:
            img = Image.open(io.BytesIO(jpeg_bytes)).convert("RGB")
            iw, ih = img.size
            scale = min(self.img_size / iw, self.img_size / ih)
            nw, nh = max(1, int(round(iw * scale))), max(1, int(round(ih * scale)))
            resized = img.resize((nw, nh), Image.BILINEAR)

            canvas = Image.new("RGB", (self.img_size, self.img_size), (114, 114, 114))
            canvas.paste(resized, ((self.img_size - nw) // 2, (self.img_size - nh) // 2))

            arr = np.asarray(canvas, dtype=np.float32) / 255.0
            blob = np.transpose(arr, (2, 0, 1))[None, ...]  # (1, 3, H, W)

            with self._lock:
                out = self.session.run(None, {self.input_name: blob})[0]

            preds = out[0]  # (84, N)
            box_w = preds[2, :]
            box_h = preds[3, :]
            valid_box = (box_w >= 20.0) & (box_h >= 20.0)
            cls_scores = preds[4:, :]  # (80, N)

            best_label = "NONE"
            best_conf = 0.0
            for cid, (mapped_lbl, min_th) in self.TARGET_CLASSES.items():
                scores = np.where(valid_box, cls_scores[cid], 0.0)
                max_c = float(np.max(scores))
                if max_c >= min_th and max_c > best_conf:
                    best_conf = max_c
                    if cid == 15 and edge_label in ("TIGER", "LEOPARD"):
                        best_label = edge_label
                    else:
                        best_label = mapped_lbl

            ms = int((time.time() - t0) * 1000)
            if best_label != "NONE":
                return True, best_label, best_conf, ms
            return False, "NONE", 0.0, ms
        except Exception as e:
            ms = int((time.time() - t0) * 1000)
            print(f"[CLOUD-AI] Inference error (falling back to edge): {e}")
            return True, edge_label, 0.90, ms


def main():
    parser = argparse.ArgumentParser(description="VisionGuard AI Firebase Cloud Server")
    parser.add_argument("--config", type=str, default=CONFIG_FILE, help="Path to config file")
    parser.add_argument("--test", action="store_true", help="Run end-to-end Firebase Cloud test and exit")
    parser.add_argument("--port", type=int, default=None, help="Port to listen on")
    args = parser.parse_args()

    config = load_config(args.config)

    if args.test:
        run_test(config)
        return

    env_port = int(os.environ.get("PORT", 0) or 0)
    port = args.port or (env_port if env_port > 0 else config.get("server", {}).get("port", 5000))
    host = "0.0.0.0" if env_port > 0 else config.get("server", {}).get("host", "0.0.0.0")

    fb_cfg = config.get("firebase", {})
    fb_manager = FirebaseCloudManager(
        key_path=fb_cfg.get("service_account_key", "./serviceAccountKey.json"),
        bucket_name=fb_cfg.get("storage_bucket", "YOUR_PROJECT_ID.appspot.com"),
        fcm_topic=fb_cfg.get("fcm_topic", "security_alerts"),
        collection=fb_cfg.get("firestore_collection", "alerts"),
        access_config=config.get("access_control", {})
    )

    print("================================================================")
    print(f"🔥 VisionGuard AI - Firebase Cloud Server")
    print("================================================================")
    print(f"📡 Ingestion Endpoint:  POST http://{host}:{port}/api/v1/alerts")
    print(f"📄 Firestore History:   GET  http://{host}:{port}/api/v1/alerts")
    print(f"☁️  Firebase Storage:   gs://{fb_manager.bucket_name}")
    print(f"🔔 FCM Topic:           '{fb_manager.fcm_topic}'")
    print("================================================================")

    base_dir = os.path.dirname(os.path.abspath(__file__))
    model_path = os.path.join(base_dir, "yolov8s.onnx")
    if not os.path.exists(model_path):
        model_path = os.path.join(base_dir, "yolov8n.onnx")
    verifier = CloudVisionVerifier(model_path=model_path, img_size=416)

    socketserver.TCPServer.allow_reuse_address = True
    server = socketserver.ThreadingTCPServer((host, port), FirebaseEdgeAIHandler)
    server.config = config
    server.firebase = fb_manager
    server.verifier = verifier
    if env_port <= 0:
        start_udp_discovery_responder(http_port=port, udp_port=5001)

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[!] Shutting down Firebase server.")

if __name__ == "__main__":
    main()
