"""
VisionGuard AI - Firebase Cloud Function (Serverless Endpoint)
Deploy to Google Firebase Cloud with: firebase deploy --only functions
Endpoint: https://<region>-<project-id>.cloudfunctions.net/upload_alert
"""

from firebase_functions import https_fn
from firebase_admin import initialize_app, storage, firestore, messaging
from datetime import datetime
import json
import time

initialize_app()

@https_fn.on_request(cors=True)
def upload_alert(req: https_fn.Request) -> https_fn.Response:
    if req.method != "POST":
        return https_fn.Response("Method Not Allowed", status=405)

    try:
        # Parse multipart form data
        metadata_str = req.form.get("metadata", "{}")
        try:
            metadata = json.loads(metadata_str)
        except Exception:
            metadata = {}

        label = str(metadata.get("label", req.form.get("label", "TARGET"))).upper()
        confidence = float(metadata.get("confidence", req.form.get("confidence", 0.90)))
        raw_dev = str(metadata.get("device_id", req.form.get("device_id", "Unit 1")))
        device_id = "Unit 1" if (not raw_dev or "esp32" in raw_dev.lower()) else raw_dev
        vision_mode = str(metadata.get("vision_mode", req.form.get("vision_mode", "DAY"))).upper()

        snapshot_file = req.files.get("snapshot")
        if not snapshot_file:
            return https_fn.Response(json.dumps({"error": "No snapshot uploaded"}), status=400, mimetype="application/json")

        timestamp_str = datetime.utcnow().strftime("%Y%m%d_%H%M%S")
        alert_id = f"alert_{timestamp_str}_{int(time.time()*1000)%10000}"
        filename = f"snapshots/{alert_id}.jpg"

        # 1. Upload to Firebase Cloud Storage
        bucket = storage.bucket()
        blob = bucket.blob(filename)
        blob.upload_from_string(snapshot_file.read(), content_type="image/jpeg")
        blob.make_public()
        snapshot_url = blob.public_url

        # 2. Add to Cloud Firestore
        db = firestore.client()
        doc_ref = db.collection("alerts").document(alert_id)
        doc_data = {
            "alert_id": alert_id,
            "device_id": device_id,
            "label": label,
            "confidence": confidence,
            "vision_mode": vision_mode,
            "snapshot_url": snapshot_url,
            "created_at": datetime.utcnow().isoformat() + "Z",
            "timestamp": firestore.SERVER_TIMESTAMP
        }
        doc_ref.set(doc_data)

        # 3. Send Targeted FCM Push Notification ONLY to authorized devices
        title = f"🚨 Unit 1: {label} Detected!"
        body = f"Alert from {device_id} | Confidence: {int(confidence * 100)}% ({vision_mode} Mode)"

        data_payload = {
            "alert_id": alert_id,
            "label": label,
            "confidence": str(confidence),
            "device_id": device_id,
            "vision_mode": vision_mode,
            "snapshot_url": snapshot_url,
            "timestamp": datetime.utcnow().isoformat() + "Z"
        }

        tokens = []
        active_keys_cache = {}
        for dev_doc in db.collection("authorized_devices").where("active", "==", True).stream():
            dev = dev_doc.to_dict() or {}
            tok = (dev.get("token") or "").strip()
            akey = (dev.get("access_key") or "").strip()
            if not tok or not akey:
                continue
            if akey not in active_keys_cache:
                kdoc = db.collection("authorized_keys").document(akey).get()
                active_keys_cache[akey] = bool(kdoc.exists and (kdoc.to_dict() or {}).get("active", False))
            if active_keys_cache[akey] and tok not in tokens:
                tokens.append(tok)

        if not tokens:
            fcm_response = "no_authorized_devices"
        else:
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
            fcm_response = f"multicast_{batch_resp.success_count}_of_{len(tokens)}"

        return https_fn.Response(
            json.dumps({
                "success": True,
                "alert_id": alert_id,
                "snapshot_url": snapshot_url,
                "fcm_id": fcm_response
            }),
            status=201,
            mimetype="application/json"
        )
    except Exception as e:
        return https_fn.Response(json.dumps({"error": str(e)}), status=500, mimetype="application/json")
