#!/usr/bin/env python3
"""
Real-Time YOLO & Edge-AI Stream/Video Viewer
Supports:
  1. Live ESP32-S3 MJPEG Stream / Fast Snapshot
  2. Local Video Files (.mp4, .avi, .mkv, .mov) for offline testing
  3. Integrated NoIR / Night-Vision IR simulation filter (Press 'N')
  4. ESP32 On-Device INT8 TFLite Model Verification Overlay (Press 'M')
  5. Multi-Target Corner Bounding Boxes: Human, Dog, Tiger (Big Cat), Bear
"""

import os
import cv2
import sys
import time
import argparse
import urllib.request
import numpy as np
from ultralytics import YOLO

# -----------------------------------------------------------------------------
# Optional TFLite Model Evaluator (Simulates exact ESP32-S3 onboard inference)
# -----------------------------------------------------------------------------
class ESP32TFLiteSimulator:
    def __init__(self, model_path="model_quant_int8.tflite"):
        self.interpreter = None
        self.input_details = None
        self.output_details = None
        self.classes = ["NONE", "HUMAN", "DOG", "TIGER", "BEAR"]

        if not os.path.exists(model_path):
            alt_path = os.path.join(os.path.dirname(__file__), model_path)
            if os.path.exists(alt_path):
                model_path = alt_path

        if os.path.exists(model_path):
            try:
                import tensorflow as tf
                self.interpreter = tf.lite.Interpreter(model_path=model_path)
                self.interpreter.allocate_tensors()
                self.input_details = self.interpreter.get_input_details()
                self.output_details = self.interpreter.get_output_details()
                print(f"[OK] ESP32 INT8 TFLite model loaded: {model_path}")
            except Exception as e:
                print(f"[!] Could not load TFLite simulator ({e})")
        else:
            print(f"[i] TFLite file '{model_path}' not found. ESP32 overlay will be simulated via YOLO.")

    def predict(self, frame_bgr):
        if self.interpreter is None:
            return None

        # Exact ESP32-S3 preprocessing: 96x96 INT8 [-128..127]
        resized = cv2.resize(frame_bgr, (96, 96), interpolation=cv2.INTER_LINEAR)
        # Convert to RGB
        rgb = cv2.cvtColor(resized, cv2.COLOR_BGR2RGB)
        
        # Quantize to int8: uint8 [0..255] - 128 -> int8 [-128..127]
        int8_input = (rgb.astype(np.int16) - 128).astype(np.int8)
        int8_input = np.expand_dims(int8_input, axis=0)

        self.interpreter.set_tensor(self.input_details[0]['index'], int8_input)
        self.interpreter.invoke()
        output_data = self.interpreter.get_tensor(self.output_details[0]['index'])[0]

        # Dequantize output probabilities
        scale, zero_point = self.output_details[0].get('quantization', (1.0, 0))
        if scale > 0:
            probs = (output_data.astype(np.float32) - zero_point) * scale
        else:
            # Fallback if unquantized output
            probs = output_data.astype(np.float32)

        probs = np.maximum(0.0, probs)
        total_p = np.sum(probs)
        if total_p > 0:
            probs = probs / total_p

        top_idx = int(np.argmax(probs))
        top_conf = float(probs[top_idx])
        label = self.classes[top_idx] if top_idx < len(self.classes) else f"CLASS_{top_idx}"
        return label, top_conf, probs

# -----------------------------------------------------------------------------
# Night-Vision / NoIR Simulation Filter
# -----------------------------------------------------------------------------
def apply_noir_night_filter(frame):
    """
    Simulates infrared camera view with IR spotlight illumination:
    - Grayscale / monochrome
    - Center spotlight falloff (IR emitter vignette)
    - Contrast boost & low-light sensor grain
    """
    h, w = frame.shape[:2]
    # Convert to grayscale
    gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)

    # Generate radial IR spotlight mask
    y, x = np.ogrid[:h, :w]
    center_y, center_x = h / 2.0, w / 2.0
    dist_sq = (x - center_x)**2 + (y - center_y)**2
    max_dist_sq = center_x**2 + center_y**2
    vignette = 1.0 - 0.45 * (dist_sq / max_dist_sq)
    vignette = np.clip(vignette, 0.25, 1.0).astype(np.float32)

    gray = (gray.astype(np.float32) * vignette)

    # Dynamic contrast stretch
    gray = np.clip((gray - 30) * 1.35 + 30, 0, 255).astype(np.uint8)

    # Add subtle sensor noise
    noise = np.random.normal(0, 4, (h, w)).astype(np.float32)
    gray = np.clip(gray.astype(np.float32) + noise, 0, 255).astype(np.uint8)

    # Back to 3 channels with slight monochrome greenish-cyan / IR tint
    b = (gray * 0.95).astype(np.uint8)
    g = gray
    r = (gray * 0.90).astype(np.uint8)
    return cv2.merge([b, g, r])

# -----------------------------------------------------------------------------
# Main Application
# -----------------------------------------------------------------------------
def main():
    parser = argparse.ArgumentParser(description="ESP32-S3 YOLO Multi-Target & Video Test Viewer")
    parser.add_argument("--video", type=str, default="",
                        help="Path to local video file (e.g. test.mp4, night_wildlife.avi)")
    parser.add_argument("--url", type=str, default="",
                        help="Stream URL (e.g. http://192.168.4.1/stream or http://<ip>/snapshot)")
    parser.add_argument("--ip", type=str, default="",
                        help="ESP32-S3 IP Address (e.g. 192.168.1.15 or 192.168.31.127)")
    parser.add_argument("--webcam", type=int, default=-1,
                        help="Webcam device index (e.g. 0)")
    parser.add_argument("--conf", type=float, default=0.45,
                        help="Initial confidence threshold (0.10 to 0.95)")
    parser.add_argument("--night", action="store_true",
                        help="Start with Night/NoIR IR simulation filter enabled")
    args = parser.parse_args()

    mode = "live"
    source = ""

    # Interactive prompt if no arguments specified
    if not args.video and not args.url and not args.ip and args.webcam < 0:
        print("=================================================================")
        print("🎥 ESP32-S3 Vision Guard: Video & Stream Testing Tool")
        print("=================================================================")
        print("Select input source:")
        print("  [1] Stream live from ESP32-S3 Camera (Wi-Fi)")
        print("  [2] Test with a Local Video File (e.g. Night/Wildlife .mp4)")
        print("  [3] Test with PC Webcam")
        choice = input("Enter choice [1, 2, or 3, default: 2]: ").strip()

        if choice == "1":
            user_ip = input("Enter ESP32 IP or URL [default: 192.168.31.127]: ").strip()
            if not user_ip:
                user_ip = "192.168.31.127"
            source = user_ip if user_ip.startswith("http") else f"http://{user_ip}/snapshot"
            mode = "live"
        elif choice == "3":
            mode = "webcam"
            source = 0
        else:
            mode = "video"
            video_input = input("Enter video file path (or drag & drop here): ").strip().strip('"').strip("'")
            if not video_input:
                # Look for any .mp4 or .avi in workspace
                candidates = [f for f in os.listdir(".") if f.lower().endswith((".mp4", ".avi", ".mkv", ".mov"))]
                if candidates:
                    video_input = candidates[0]
                    print(f"[i] Using workspace video: {video_input}")
                else:
                    print("[!] No video path entered. Please enter a valid path.")
                    sys.exit(1)
            source = video_input
    elif args.video:
        mode = "video"
        source = args.video
    elif args.webcam >= 0:
        mode = "webcam"
        source = args.webcam
    else:
        mode = "live"
        if args.url:
            source = args.url
        else:
            source = f"http://{args.ip.strip()}/snapshot"

    print("=================================================================")
    print("🚀 Loading YOLOv8 Multi-Target Model...")
    print("=================================================================")
    model = YOLO("yolov8n.pt")
    tflite_sim = ESP32TFLiteSimulator()

    target_classes = {
        0: "HUMAN",
        16: "DOG",
        15: "TIGER",
        21: "BEAR"
    }

    colors = {
        0:  (0, 230, 115),   # Human: Emerald Green
        16: (0, 180, 255),   # Dog: Amber Gold
        15: (0, 85, 255),    # Tiger: Vivid Electric Orange
        21: (255, 120, 90),  # Bear: Royal Indigo
    }

    window_name = "ESP32-S3 Vision Guard (Video / Live Testing)"
    cv2.namedWindow(window_name, cv2.WINDOW_NORMAL)
    cv2.resizeWindow(window_name, 1020, 720)

    current_thresh = int(args.conf * 100)
    cv2.createTrackbar("Confidence %", window_name, current_thresh, 100, lambda x: None)

    cap = None
    if mode in ["video", "webcam"]:
        cap = cv2.VideoCapture(source)
        if not cap.isOpened():
            print(f"[ERROR] Failed to open video source: {source}")
            sys.exit(1)
        fps = cap.get(cv2.CAP_PROP_FPS)
        frame_delay = max(10, int(1000 / (fps if fps > 0 else 30)))
        print(f"[OK] Opened video '{source}' at {fps:.1f} FPS.")
    else:
        snapshot_url = source.replace("/stream", "/snapshot")
        if not snapshot_url.startswith("http"):
            snapshot_url = f"http://{snapshot_url}"
        print(f"[INFO] Connecting to ESP32-S3 Camera at: {snapshot_url}")
        frame_delay = 15

    print("\n[KEYBOARD SHORTCUTS]:")
    print("  • 'N' : Toggle Night-Vision / NoIR IR simulation filter")
    print("  • 'M' : Toggle ESP32 INT8 TFLite Model HUD overlay")
    print("  • 'SPACE' : Pause / Resume video")
    print("  • 'R' : Replay video from beginning")
    print("  • 'Q' or 'ESC' : Quit\n")

    noir_filter_active = args.night
    tflite_overlay_active = True
    is_paused = False

    while True:
        if not is_paused:
            if mode in ["video", "webcam"]:
                ret, frame = cap.read()
                if not ret:
                    if mode == "video":
                        # Loop video seamlessly
                        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
                        continue
                    else:
                        break
            else:
                try:
                    req = urllib.request.Request(snapshot_url, headers={'User-Agent': 'YOLOViewer/1.0'})
                    with urllib.request.urlopen(req, timeout=1.5) as resp:
                        img_bytes = resp.read()
                        frame = cv2.imdecode(np.frombuffer(img_bytes, np.uint8), cv2.IMREAD_COLOR)
                except Exception:
                    frame = None

        if frame is None:
            key = cv2.waitKey(50) & 0xFF
            if key == ord('q') or key == 27:
                break
            continue

        # Apply NoIR IR Night simulation if toggled
        display_frame = frame.copy()
        if noir_filter_active:
            display_frame = apply_noir_night_filter(display_frame)

        trackbar_val = cv2.getTrackbarPos("Confidence %", window_name)
        conf_threshold = max(0.10, trackbar_val / 100.0)

        # Run YOLO inference
        results = model.predict(display_frame, conf=conf_threshold, classes=[0, 15, 16, 21], verbose=False)

        peak_human = 0.0
        peak_dog   = 0.0
        peak_tiger = 0.0
        peak_bear  = 0.0

        for r in results:
            for box in r.boxes:
                cls_id = int(box.cls[0].item())
                conf = float(box.conf[0].item())
                x1, y1, x2, y2 = map(int, box.xyxy[0].tolist())

                label_name = target_classes.get(cls_id, "OBJECT")
                color = colors.get(cls_id, (255, 255, 255))

                if cls_id == 0:
                    if conf > peak_human: peak_human = conf
                elif cls_id == 16:
                    if conf > peak_dog: peak_dog = conf
                elif cls_id == 15:
                    if conf > peak_tiger: peak_tiger = conf
                elif cls_id == 21:
                    if conf > peak_bear: peak_bear = conf

                # Draw bounding box & corner accents
                cv2.rectangle(display_frame, (x1, y1), (x2, y2), color, 2)
                corner_len = min(18, max(4, (x2 - x1) // 4), max(4, (y2 - y1) // 4))
                cv2.line(display_frame, (x1, y1), (x1 + corner_len, y1), color, 4)
                cv2.line(display_frame, (x1, y1), (x1, y1 + corner_len), color, 4)
                cv2.line(display_frame, (x2, y1), (x2 - corner_len, y1), color, 4)
                cv2.line(display_frame, (x2, y1), (x2, y1 + corner_len), color, 4)
                cv2.line(display_frame, (x1, y2), (x1 + corner_len, y2), color, 4)
                cv2.line(display_frame, (x1, y2), (x1, y2 - corner_len), color, 4)
                cv2.line(display_frame, (x2, y2), (x2 - corner_len, y2), color, 4)
                cv2.line(display_frame, (x2, y2), (x2, y2 - corner_len), color, 4)

                badge_text = f"{label_name} {conf*100:.1f}%"
                (tw, th), _ = cv2.getTextSize(badge_text, cv2.FONT_HERSHEY_SIMPLEX, 0.55, 2)
                cv2.rectangle(display_frame, (x1, max(0, y1 - th - 8)), (x1 + tw + 10, max(0, y1)), color, -1)
                cv2.putText(display_frame, badge_text, (x1 + 5, max(12, y1 - 5)),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.55, (10, 10, 10), 2, cv2.LINE_AA)

        # Run ESP32 INT8 TFLite Simulator if enabled
        tflite_text = ""
        if tflite_overlay_active and tflite_sim.interpreter is not None:
            pred = tflite_sim.predict(display_frame)
            if pred:
                t_label, t_conf, _ = pred
                tflite_text = f" | ESP32-TFLite: {t_label} ({t_conf*100:.1f}%)"

        # Top HUD Bar
        hud_bg = display_frame.copy()
        cv2.rectangle(hud_bg, (0, 0), (display_frame.shape[1], 50), (15, 23, 42), -1)
        display_frame = cv2.addWeighted(hud_bg, 0.80, display_frame, 0.20, 0)

        filter_status = "[IR/NoIR ON]" if noir_filter_active else "[RGB Normal]"
        source_label = f"VIDEO: {os.path.basename(str(source))}" if mode == "video" else f"STREAM: {source}"
        hud_text = f"{filter_status} {source_label} | H: {peak_human*100:.0f}% D: {peak_dog*100:.0f}% T: {peak_tiger*100:.0f}% B: {peak_bear*100:.0f}%{tflite_text}"
        cv2.putText(display_frame, hud_text, (10, 32), cv2.FONT_HERSHEY_SIMPLEX, 0.50, (255, 255, 255), 2, cv2.LINE_AA)

        cv2.imshow(window_name, display_frame)

        wait_time = 1 if is_paused else frame_delay
        key = cv2.waitKey(wait_time) & 0xFF

        if key == ord('q') or key == 27:
            break
        elif key == ord('n') or key == ord('N'):
            noir_filter_active = not noir_filter_active
            print(f"[*] Night-Vision / NoIR Filter: {'ENABLED' if noir_filter_active else 'DISABLED'}")
        elif key == ord('m') or key == ord('M'):
            tflite_overlay_active = not tflite_overlay_active
            print(f"[*] ESP32-TFLite Simulator Overlay: {'ENABLED' if tflite_overlay_active else 'DISABLED'}")
        elif key == 32:  # SPACE
            is_paused = not is_paused
            print(f"[*] Playback: {'PAUSED' if is_paused else 'RESUMED'}")
        elif key == ord('r') or key == ord('R'):
            if cap:
                cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
                print("[*] Video rewound to beginning.")

    if cap:
        cap.release()
    cv2.destroyAllWindows()

if __name__ == "__main__":
    main()
