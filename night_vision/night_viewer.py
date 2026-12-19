#!/usr/bin/env python3
"""
=============================================================================
NIGHT-VISION VIDEO & STREAM TEST VIEWER (ESP32-S3 Standalone Verified)
=============================================================================
Features:
- Select Source: ESP32 NoIR Camera, PC Webcam, or Upload Local Video File
- When Webcam or Video is selected:
    Frames are passed through the NoIR IR filter and sent directly to the
    ESP32-S3 chip (/infer_frame) for REAL on-chip inference & LED/Buzzer alerts!
- Falls back to local INT8 TFLite simulator if ESP32 is offline
- YOLOv8 Multi-Target Corner Bounding Boxes: Human, Dog, Tiger, Bear
- Interactive Confidence Slider, Pause, and Replay Controls
=============================================================================
"""

import os
import cv2
import sys
import json
import time
import argparse
import threading
import urllib.request
import numpy as np
from ultralytics import YOLO

def send_frame_to_esp(frame_bgr, esp_ip):
    """
    Sends frame to ESP32 /infer_frame for 100% on-device embedded inference.
    Triggers physical LED & Buzzer on the ESP32 board!
    """
    if not esp_ip:
        return None
    try:
        base_url = f"http://{esp_ip}" if not esp_ip.startswith("http") else esp_ip
        url = f"{base_url.rstrip('/')}/infer_frame?vision_mode=night"
        h, w = frame_bgr.shape[:2]
        if w > 640 or h > 480:
            scale = min(640.0 / w, 480.0 / h)
            frame_resized = cv2.resize(frame_bgr, (int(w * scale), int(h * scale)))
        else:
            frame_resized = frame_bgr

        _, enc = cv2.imencode('.jpg', frame_resized, [int(cv2.IMWRITE_JPEG_QUALITY), 80])
        req = urllib.request.Request(url, data=enc.tobytes(), headers={'Content-Type': 'image/jpeg'})
        with urllib.request.urlopen(req, timeout=1.2) as resp:
            data = resp.read().decode('utf-8')
            return json.loads(data)
    except Exception:
        return None

def apply_noir_ir_filter(frame):
    h, w = frame.shape[:2]
    gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)

    y, x = np.ogrid[:h, :w]
    center_y, center_x = h / 2.0, w / 2.0
    dist_sq = (x - center_x)**2 + (y - center_y)**2
    max_dist_sq = center_x**2 + center_y**2
    vignette = 1.0 - 0.45 * (dist_sq / max_dist_sq)
    vignette = np.clip(vignette, 0.25, 1.0).astype(np.float32)

    gray = (gray.astype(np.float32) * vignette)
    gray = np.clip((gray - 30) * 1.35 + 30, 0, 255).astype(np.uint8)

    noise = np.random.normal(0, 4, (h, w)).astype(np.float32)
    gray = np.clip(gray.astype(np.float32) + noise, 0, 255).astype(np.uint8)

    b = (gray * 0.95).astype(np.uint8)
    g = gray
    r = (gray * 0.90).astype(np.uint8)
    return cv2.merge([b, g, r])

class NightTFLiteSimulator:
    def __init__(self, model_path="model_quant_int8_night.tflite"):
        self.interpreter = None
        self.input_details = None
        self.output_details = None
        self.classes = ["NONE", "HUMAN", "DOG", "TIGER", "BEAR"]

        candidates = [
            model_path,
            os.path.join(os.path.dirname(__file__), model_path),
            os.path.join(os.path.dirname(__file__), "..", "model_quant_int8.tflite")
        ]
        found_path = None
        for p in candidates:
            if os.path.exists(p):
                found_path = p
                break

        if found_path:
            try:
                import tensorflow as tf
                self.interpreter = tf.lite.Interpreter(model_path=found_path)
                self.interpreter.allocate_tensors()
                self.input_details = self.interpreter.get_input_details()
                self.output_details = self.interpreter.get_output_details()
                print(f"[OK] Fallback Night-Vision INT8 Model loaded: {found_path}")
            except Exception as e:
                print(f"[!] Could not load Night TFLite simulator ({e})")
        else:
            print("[i] Night TFLite file not found.")

    def predict(self, frame_bgr):
        if self.interpreter is None:
            return None

        # Center-crop to 1:1 square aspect ratio
        h, w = frame_bgr.shape[:2]
        crop_dim = min(h, w)
        sy = (h - crop_dim) // 2
        sx = (w - crop_dim) // 2
        square_crop = frame_bgr[sy:sy+crop_dim, sx:sx+crop_dim]

        target_h, target_w = self.input_details[0]['shape'][1:3]
        resized = cv2.resize(square_crop, (target_w, target_h), interpolation=cv2.INTER_AREA)

        # Apply grayscale IR transform
        gray = cv2.cvtColor(resized, cv2.COLOR_BGR2GRAY)
        ir_rgb = cv2.merge([gray, gray, gray]).astype(np.float32)

        in_scale, in_zp = self.input_details[0].get('quantization', (1.0, 0))
        norm = (ir_rgb / 127.5) - 1.0
        int8_input = np.round(norm / in_scale + in_zp).astype(np.int8)
        int8_input = np.expand_dims(int8_input, axis=0)

        self.interpreter.set_tensor(self.input_details[0]['index'], int8_input)
        self.interpreter.invoke()
        output_data = self.interpreter.get_tensor(self.output_details[0]['index'])[0]

        scale, zero_point = self.output_details[0].get('quantization', (1.0, 0))
        if scale > 0:
            probs = (output_data.astype(np.float32) - zero_point) * scale
        else:
            probs = output_data.astype(np.float32)

        probs = np.maximum(0.0, probs)
        total_p = np.sum(probs)
        if total_p > 0:
            probs = probs / total_p

        top_idx = int(np.argmax(probs))
        top_conf = float(probs[top_idx])
        label = self.classes[top_idx] if top_idx < len(self.classes) else f"CLASS_{top_idx}"
        return label, top_conf, probs

def main():
    parser = argparse.ArgumentParser(description="Night-Vision Video & Stream Testing Tool")
    parser.add_argument("--source", type=str, default="", choices=["esp", "webcam", "video"],
                        help="Input source: esp, webcam, or video")
    parser.add_argument("--video", type=str, default="", help="Path to local video file (.mp4/.avi)")
    parser.add_argument("--esp-ip", type=str, default="192.168.31.127",
                        help="ESP32-S3 IP address for live stream or remote processing")
    parser.add_argument("--webcam", type=int, default=-1, help="Webcam device index (0, 1)")
    parser.add_argument("--conf", type=float, default=0.45, help="Confidence threshold")
    parser.add_argument("--no-ir-sim", action="store_true", help="Disable IR simulation (if video is already IR)")
    args = parser.parse_args()

    mode = args.source
    video_path = args.video
    webcam_idx = args.webcam
    esp_ip = args.esp_ip

    if not mode and not video_path and webcam_idx < 0:
        print("=================================================================")
        print("🌙  ESP32-S3 NIGHT-VISION TEST VIEWER (NoIR / IR Mode)")
        print("=================================================================")
        print("Select input source:")
        print("  [1] ESP32 Camera (Live Wi-Fi Stream from ESP32)")
        print("  [2] PC Web Camera (Capture -> NoIR Filter -> Process ON ESP32-S3)")
        print("  [3] Upload / Test Local Video (.mp4 -> NoIR Filter -> Process ON ESP32-S3)")
        choice = input("Enter choice [1, 2, or 3, default: 2]: ").strip()

        if choice == "1":
            mode = "esp"
            ip_in = input(f"Enter ESP32 IP [default: {esp_ip}]: ").strip()
            if ip_in: esp_ip = ip_in
        elif choice == "3":
            mode = "video"
            v = input("Enter video file path (or drag & drop here): ").strip().strip('"').strip("'")
            if not v:
                candidates = [f for f in os.listdir(".") if f.lower().endswith((".mp4", ".avi", ".mkv", ".mov"))]
                if candidates:
                    v = candidates[0]
                    print(f"[i] Using workspace video: {v}")
                else:
                    print("[!] No video file found. Please provide a path.")
                    sys.exit(1)
            video_path = v
            ip_in = input(f"Enter ESP32 IP to process frames [default: {esp_ip}, or blank for PC sim]: ").strip()
            if ip_in: esp_ip = ip_in
        else:
            mode = "webcam"
            webcam_idx = 0
            ip_in = input(f"Enter ESP32 IP to process frames [default: {esp_ip}, or blank for PC sim]: ").strip()
            if ip_in: esp_ip = ip_in

    print("=================================================================")
    print("🚀 Initializing YOLOv8 & Night-Vision Engine...")
    print("=================================================================")
    model = YOLO("yolov8n.pt")
    tflite_sim = NightTFLiteSimulator()

    target_classes = {0: "HUMAN", 16: "DOG", 15: "TIGER", 21: "BEAR"}
    colors = {
        0:  (0, 230, 115),   # Human: Emerald Green
        16: (0, 180, 255),   # Dog: Amber Gold
        15: (0, 85, 255),    # Tiger: Vivid Electric Orange
        21: (255, 120, 90),  # Bear: Royal Indigo
    }

    window_name = "Night-Vision Guard (ESP32-S3 NoIR Processing)"
    cv2.namedWindow(window_name, cv2.WINDOW_NORMAL)
    cv2.resizeWindow(window_name, 1020, 720)

    current_thresh = int(args.conf * 100)
    cv2.createTrackbar("Confidence %", window_name, current_thresh, 100, lambda x: None)

    cap = None
    if mode == "webcam":
        print(f"[OK] Opening PC Web Camera (Device {webcam_idx})...")
        cap = cv2.VideoCapture(webcam_idx if webcam_idx >= 0 else 0)
        if not cap.isOpened():
            print(f"[ERROR] Cannot open PC Web Camera {webcam_idx}")
            sys.exit(1)
        frame_delay = 30
    elif mode == "video":
        print(f"[OK] Opening Video File: '{video_path}'...")
        cap = cv2.VideoCapture(video_path)
        if not cap.isOpened():
            print(f"[ERROR] Cannot open video: {video_path}")
            sys.exit(1)
        fps = cap.get(cv2.CAP_PROP_FPS)
        frame_delay = max(10, int(1000 / (fps if fps > 0 else 30)))
    else:  # ESP32 camera stream
        snapshot_url = f"http://{esp_ip}/snapshot" if not esp_ip.startswith("http") else f"{esp_ip}/snapshot"
        print(f"[INFO] Connecting to ESP32 Camera at: {snapshot_url}")
        frame_delay = 20

    if esp_ip:
        try:
            base_url = f"http://{esp_ip}" if not esp_ip.startswith("http") else esp_ip
            ctrl_url = f"{base_url.rstrip('/')}/control?vision_mode=night"
            req = urllib.request.Request(ctrl_url, headers={'User-Agent': 'NightViewer/1.0'})
            urllib.request.urlopen(req, timeout=2.0)
            print(f"[OK] ESP32 ({esp_ip}) tuned to 🌙 NIGHT-VISION (NoIR Monochrome & 32x Gain Boost)")
        except Exception as e:
            print(f"[i] Could not send remote vision_mode command to ESP32: {e}")

    print("\n[KEYBOARD CONTROLS]:")
    print("  • 'N' : Toggle NoIR IR Filter ON/OFF")
    print("  • 'V' : Start / Stop Recording IR Video (.mp4)")
    print("  • 'S' : Capture Instant IR Snapshot (.jpg)")
    print("  • 'SPACE' : Pause / Resume")
    print("  • 'R' : Replay video from beginning")
    print("  • 'Q' or 'ESC' : Quit\n")

    ir_filter_active = not args.no_ir_sim
    is_paused = False
    latest_esp_result = None
    last_esp_call = 0.0

    video_writer = None
    is_recording = False
    record_filename = ""

    def async_esp_infer(f, ip):
        nonlocal latest_esp_result
        res = send_frame_to_esp(f, ip)
        if res:
            latest_esp_result = res

    while True:
        if not is_paused:
            if mode in ["webcam", "video"]:
                ret, frame = cap.read()
                if not ret:
                    if mode == "video":
                        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
                        continue
                    else:
                        break
            else:
                try:
                    req = urllib.request.Request(snapshot_url, headers={'User-Agent': 'NightViewer/1.0'})
                    with urllib.request.urlopen(req, timeout=1.5) as resp:
                        img_bytes = resp.read()
                        frame = cv2.imdecode(np.frombuffer(img_bytes, np.uint8), cv2.IMREAD_COLOR)
                except Exception:
                    frame = None

        if frame is None:
            key = cv2.waitKey(40) & 0xFF
            if key == ord('q') or key == 27: break
            continue

        display_frame = frame.copy()
        if ir_filter_active:
            display_frame = apply_noir_ir_filter(display_frame)

        now = time.time()
        # Send frame to ESP32 for REAL On-Device processing (every ~250ms)
        if mode in ["webcam", "video"] and esp_ip and (now - last_esp_call > 0.25):
            last_esp_call = now
            threading.Thread(target=async_esp_infer, args=(display_frame.copy(), esp_ip), daemon=True).start()

        trackbar_val = cv2.getTrackbarPos("Confidence %", window_name)
        conf_threshold = max(0.10, trackbar_val / 100.0)

        # Run YOLO bounding boxes
        results = model.predict(display_frame, conf=conf_threshold, classes=[0, 15, 16, 21], verbose=False)

        peak_human, peak_dog, peak_tiger, peak_bear = 0.0, 0.0, 0.0, 0.0

        for r in results:
            for box in r.boxes:
                cls_id = int(box.cls[0].item())
                conf = float(box.conf[0].item())
                x1, y1, x2, y2 = map(int, box.xyxy[0].tolist())

                label_name = target_classes.get(cls_id, "OBJECT")
                color = colors.get(cls_id, (255, 255, 255))

                if cls_id == 0: peak_human = max(peak_human, conf)
                elif cls_id == 16: peak_dog = max(peak_dog, conf)
                elif cls_id == 15: peak_tiger = max(peak_tiger, conf)
                elif cls_id == 21: peak_bear = max(peak_bear, conf)

                cv2.rectangle(display_frame, (x1, y1), (x2, y2), color, 2)
                corner_len = min(18, max(4, (x2 - x1) // 4), max(4, (y2 - y1) // 4))
                cv2.line(display_frame, (x1, y1), (x1 + corner_len, y1), color, 4)
                cv2.line(display_frame, (x1, y1), (x1, y1 + corner_len), color, 4)
                cv2.line(display_frame, (x2, y1), (x2 - corner_len, y1), color, 4)
                cv2.line(display_frame, (x2, y1), (x2, y1 + corner_len), color, 4)
                cv2.line(display_frame, (x1, y2), (x1 + corner_len, y2), color, 4)
                cv2.line(display_frame, (x1, y2), (x1 + corner_len, y2), color, 4)
                cv2.line(display_frame, (x2, y2), (x2 - corner_len, y2), color, 4)
                cv2.line(display_frame, (x2, y2), (x2, y2 - corner_len), color, 4)

                badge_text = f"{label_name} {conf*100:.1f}%"
                (tw, th), _ = cv2.getTextSize(badge_text, cv2.FONT_HERSHEY_SIMPLEX, 0.55, 2)
                cv2.rectangle(display_frame, (x1, max(0, y1 - th - 8)), (x1 + tw + 10, max(0, y1)), color, -1)
                cv2.putText(display_frame, badge_text, (x1 + 5, max(12, y1 - 5)),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.55, (10, 10, 10), 2, cv2.LINE_AA)

        # Status Overlay
        esp_text = ""
        if latest_esp_result:
            r_str = latest_esp_result.get("result", "NONE").replace("_DETECTED", "")
            r_ms  = latest_esp_result.get("infer_ms", 0)
            esp_text = f" | ⚡ ESP32-CHIP: {r_str} ({r_ms}ms)"
        elif tflite_sim.interpreter is not None:
            pred = tflite_sim.predict(display_frame)
            if pred:
                t_label, t_conf, _ = pred
                esp_text = f" | 💻 PC-TFLite: {t_label} ({t_conf*100:.0f}%)"

        hud_bg = display_frame.copy()
        cv2.rectangle(hud_bg, (0, 0), (display_frame.shape[1], 48), (15, 23, 42), -1)
        display_frame = cv2.addWeighted(hud_bg, 0.80, display_frame, 0.20, 0)

        filter_status = "[NoIR/IR ON]" if ir_filter_active else "[IR OFF]"
        src_title = "WEBCAM" if mode == "webcam" else (os.path.basename(str(video_path)) if mode == "video" else "ESP32-CAM")
        hud_text = f"🌙 NIGHT-VISION {filter_status} [{src_title}] | H: {peak_human*100:.0f}% D: {peak_dog*100:.0f}% T: {peak_tiger*100:.0f}% B: {peak_bear*100:.0f}%{esp_text}"
        cv2.putText(display_frame, hud_text, (10, 32), cv2.FONT_HERSHEY_SIMPLEX, 0.48, (255, 255, 255), 2, cv2.LINE_AA)

        if is_recording and video_writer is not None:
            video_writer.write(display_frame)
            cv2.circle(display_frame, (display_frame.shape[1] - 80, 24), 7, (0, 0, 255), -1)
            cv2.putText(display_frame, "REC", (display_frame.shape[1] - 65, 30),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.55, (0, 0, 255), 2, cv2.LINE_AA)

        cv2.imshow(window_name, display_frame)

        wait_time = 1 if is_paused else frame_delay
        key = cv2.waitKey(wait_time) & 0xFF

        if key == ord('q') or key == 27:
            break
        elif key == ord('n') or key == ord('N'):
            ir_filter_active = not ir_filter_active
            print(f"[*] NoIR IR Filter: {'ON' if ir_filter_active else 'OFF'}")
        elif key == ord('v') or key == ord('V'):
            is_recording = not is_recording
            if is_recording:
                h_rec, w_rec = display_frame.shape[:2]
                record_filename = f"night_ir_capture_{int(time.time())}.mp4"
                fourcc = cv2.VideoWriter_fourcc(*'mp4v')
                video_writer = cv2.VideoWriter(record_filename, fourcc, 20.0, (w_rec, h_rec))
                print(f"[REC] >>> Started Recording IR Video: {record_filename} <<<")
            else:
                if video_writer:
                    video_writer.release()
                    video_writer = None
                print(f"[REC] >>> Saved IR Video Recording: {record_filename} <<<")
        elif key == ord('s') or key == ord('S'):
            snap_file = f"night_ir_snapshot_{int(time.time())}.jpg"
            cv2.imwrite(snap_file, display_frame)
            print(f"[SNAP] >>> Saved IR Snapshot: {snap_file} <<<")
        elif key == 32:  # SPACE
            is_paused = not is_paused
        elif key == ord('r') or key == ord('R'):
            if cap: cap.set(cv2.CAP_PROP_POS_FRAMES, 0)

    if video_writer:
        video_writer.release()
    if cap: cap.release()
    cv2.destroyAllWindows()

if __name__ == "__main__":
    main()
