"""
================================================================================
VisionGuard AI - Edge-AI Alert & Snapshot Simulator
================================================================================
Simulates ESP32-S3 multipart detection alerts with real photos from the project:
  - Supports: HUMAN, DOG, TIGER, BEAR, or RANDOM classes
  - Automatically loads real JPEG photos from dataset/ or project snapshots
  - Posts to backend server (default: http://localhost:5000/api/v1/alerts)
  - Triggers SSE broadcast -> Drops Heads-Up BigPicture notification on Android!
================================================================================
Usage:
  python backend/test_post.py                     # Posts a random alert with real image
  python backend/test_post.py --label DOG          # Posts a DOG detection with real dog photo
  python backend/test_post.py --label HUMAN        # Posts a HUMAN detection
  python backend/test_post.py --loop 5             # Posts an alert every 5 seconds
================================================================================
"""

import os
import sys
import glob
import json
import time
import uuid
import random
import argparse
import urllib.request
import urllib.error

# Windows console UTF-8 support
if sys.platform.startswith("win"):
    try:
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    except Exception:
        pass

ROOT_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DATASET_DIR = os.path.join(ROOT_DIR, "dataset")

CLASSES = ["HUMAN", "DOG", "TIGER", "BEAR"]

def find_image_for_class(target_class, custom_path=None):
    """
    Finds a real JPEG snapshot for the target detection class.
    """
    if custom_path and os.path.exists(custom_path):
        return custom_path

    target_class = target_class.upper()
    
    # 1. Look in dataset/<CLASS>/
    class_dir = os.path.join(DATASET_DIR, target_class)
    if os.path.isdir(class_dir):
        jpgs = glob.glob(os.path.join(class_dir, "*.jpg")) + glob.glob(os.path.join(class_dir, "*.jpeg"))
        if jpgs:
            # Pick a real image
            return random.choice(jpgs)

    # 2. Look in root directory for snapshots matching class
    if target_class == "HUMAN":
        candidates = [
            os.path.join(ROOT_DIR, "debug_snapshot.jpg"),
            os.path.join(ROOT_DIR, "user_person_crop.jpg"),
            os.path.join(ROOT_DIR, "debug_user_crop.jpg"),
            os.path.join(ROOT_DIR, "new_video_crop.jpg")
        ]
        for c in candidates:
            if os.path.exists(c):
                return c

    # 3. Any fallback JPG in root
    fallback_jpgs = glob.glob(os.path.join(ROOT_DIR, "*.jpg"))
    if fallback_jpgs:
        return random.choice(fallback_jpgs)

    return None

def build_multipart_body(metadata_dict, image_bytes, filename="snapshot.jpg"):
    boundary = f"----VisionGuardBoundary{uuid.uuid4().hex}"
    body = bytearray()

    # Metadata part
    body.extend(f"--{boundary}\r\n".encode())
    body.extend(b'Content-Disposition: form-data; name="metadata"\r\n')
    body.extend(b'Content-Type: application/json\r\n\r\n')
    body.extend(json.dumps(metadata_dict).encode("utf-8"))
    body.extend(b"\r\n")

    # Snapshot image part
    body.extend(f"--{boundary}\r\n".encode())
    body.extend(f'Content-Disposition: form-data; name="snapshot"; filename="{filename}"\r\n'.encode())
    body.extend(b"Content-Type: image/jpeg\r\n\r\n")
    body.extend(image_bytes)
    body.extend(b"\r\n")

    # End boundary
    body.extend(f"--{boundary}--\r\n".encode())

    content_type = f"multipart/form-data; boundary={boundary}"
    return bytes(body), content_type

def send_alert(url, label, confidence, vision_mode, device_id, image_path=None):
    # Resolve target image
    selected_image = find_image_for_class(label, image_path)

    if selected_image and os.path.exists(selected_image):
        with open(selected_image, "rb") as f:
            image_data = f.read()
        rel_img = os.path.relpath(selected_image, ROOT_DIR)
        img_info = f"{rel_img} ({len(image_data)/1024:.1f} KB)"
    else:
        # Minimal synthetic valid JPEG JFIF
        image_data = (
            b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x01\x00`\x00`\x00\x00"
            b"\xFF\xDB\x00C\x00\x08\x06\x06\x07\x06\x05\x08\x07\x07\x07\t\t"
            b"\x08\n\x0c\x14\r\x0c\x0b\x0b\x0c\x19\x12\x13\x0f\x14\x1d\x1a"
            b"\x1f\x1e\x1d\x1a\x1c\x1c $.' \",#\x1c\x1c(7),01444\x1f'9=82<.342"
            b"\xFF\xC0\x00\x0b\x08\x00\x10\x00\x10\x01\x01\x11\x00\xFF\xC4\x00"
            b"\x1f\x00\x00\x01\x05\x01\x01\x01\x01\x01\x01\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x01\x02\x03\x04\x05\x06\x07\x08\t\n\x0b\xFF\xDA\x00"
            b"\x08\x01\x01\x00\x00?\x00\xbf\x00\xFF\xD9"
        )
        img_info = "Synthetic JPEG buffer"

    metadata = {
        "device_id": device_id,
        "label": label.upper(),
        "confidence": round(confidence, 2),
        "vision_mode": vision_mode.upper(),
        "simulated": True
    }

    body, content_type = build_multipart_body(metadata, image_data)

    print("-" * 65)
    print(f"🎯 Target Class: {metadata['label']}")
    print(f"📊 Confidence:   {metadata['confidence']*100:.1f}%")
    print(f"🌙 Vision Mode:  {metadata['vision_mode']}")
    print(f"📷 Snapshot:     {img_info}")
    print(f"🌐 Server URL:   {url}")
    print("⏳ Posting to backend server...")

    req = urllib.request.Request(
        url,
        data=body,
        headers={
            "Content-Type": content_type,
            "Content-Length": str(len(body)),
            "User-Agent": "VisionGuard-Simulator/2.0"
        },
        method="POST"
    )

    try:
        start_t = time.time()
        with urllib.request.urlopen(req, timeout=10) as resp:
            elapsed = (time.time() - start_t) * 1000
            resp_data = resp.read().decode("utf-8")
            status = resp.getcode()
            print(f"✅ [SUCCESS {status}] Ingested in {elapsed:.0f}ms!")
            print(f"📢 Server Response: {resp_data}")
            print("🚀 Notification broadcasted over SSE to Android App & Web Dashboard!")
            return True
    except urllib.error.URLError as e:
        print(f"❌ [CONNECTION ERROR]: {e}")
        print("💡 Hint: Make sure backend server is running: python backend/server.py")
        return False
    except Exception as e:
        print(f"❌ [ERROR]: {e}")
        return False

def main():
    parser = argparse.ArgumentParser(description="VisionGuard AI Detection Simulator")
    parser.add_argument("--label", type=str, default="RANDOM",
                        choices=["HUMAN", "DOG", "TIGER", "BEAR", "RANDOM"],
                        help="Target label (HUMAN, DOG, TIGER, BEAR, or RANDOM)")
    parser.add_argument("--confidence", type=float, default=None,
                        help="Confidence score 0.0 - 1.0 (default: random 0.85-0.98)")
    parser.add_argument("--mode", type=str, default="DAY",
                        choices=["DAY", "NIGHT", "RANDOM"],
                        help="Vision mode (DAY, NIGHT, or RANDOM)")
    parser.add_argument("--device", type=str, default="Unit 1",
                        help="Hardware Node ID")
    parser.add_argument("--image", type=str, default=None,
                        help="Custom path to image file")
    parser.add_argument("--url", type=str, default="http://localhost:5000/api/v1/alerts",
                        help="Backend ingestion URL")
    parser.add_argument("--loop", type=float, default=0,
                        help="Loop interval in seconds (0 = run once)")
    parser.add_argument("--count", type=int, default=1,
                        help="Number of alerts to send when not looping")

    args = parser.parse_args()

    print("=" * 65)
    print("🚨 VisionGuard AI - Live Alert & Notification Simulator")
    print("=" * 65)

    def trigger_one():
        label = random.choice(CLASSES) if args.label.upper() == "RANDOM" else args.label.upper()
        conf = args.confidence if args.confidence is not None else round(random.uniform(0.85, 0.98), 2)
        mode = random.choice(["DAY", "NIGHT"]) if args.mode.upper() == "RANDOM" else args.mode.upper()
        return send_alert(args.url, label, conf, mode, args.device, args.image)

    if args.loop > 0:
        print(f"🔄 Continuous simulation mode: sending an alert every {args.loop}s (Ctrl+C to stop)...")
        iteration = 1
        try:
            while True:
                print(f"\n[Loop #{iteration}]")
                trigger_one()
                iteration += 1
                time.sleep(args.loop)
        except KeyboardInterrupt:
            print("\n🛑 Simulation stopped by user.")
    else:
        for i in range(args.count):
            if i > 0:
                time.sleep(1)
            trigger_one()

    print("-" * 65)

if __name__ == "__main__":
    main()
