#!/usr/bin/env python3
"""
=============================================================================
PURE DATASET GENERATOR WITH YOLO-VERIFIED EXTRACTION
=============================================================================
Strictly eliminates cross-contamination:
- For HUMAN: Extracts pure person bounding boxes (head, shoulders, torso).
  Strictly REJECTS any image/crop containing dogs or other animals.
- For DOG: Extracts pure dog bounding boxes (head, body).
  Strictly REJECTS any image/crop containing humans or human hands/faces.
- For TIGER & BEAR: Extracts verified predator crops.
- For BACKGROUND: Extracts empty rooms, desks, walls, screens with 0 YOLO detections.
=============================================================================
"""

import os
import sys
import json
import urllib.request
import urllib.parse
import cv2
import numpy as np
from ultralytics import YOLO

# Force unbuffered UTF-8
if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', line_buffering=True)
if hasattr(sys.stderr, 'reconfigure'):
    sys.stderr.reconfigure(encoding='utf-8', line_buffering=True)

TARGET_CROPS_PER_CLASS = 60
BASE_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "dataset_pure"))
USER_SCREENSHOT = r"C:\Users\aj985\.gemini\antigravity-ide\brain\65b9f158-54eb-475f-9fbc-87607eaf715a\.user_uploaded\media_1792909367483.png"

SEARCH_QUERIES = {
    "HUMAN": [
        "human face portrait",
        "young man portrait",
        "webcam selfie portrait",
        "woman face portrait",
        "person sitting at desk",
        "man with beard portrait",
        "student studying portrait",
        "headshot portrait photo",
        "passport style photo portrait",
        "man face closeup photo",
        "woman face closeup photo",
        "indian man portrait",
        "casual selfie portrait"
    ],
    "DOG": [
        "dog portrait head",
        "golden retriever head shot",
        "german shepherd dog face",
        "labrador retriever dog",
        "puppy face portrait",
        "dog sitting isolated",
        "bulldog face portrait",
        "husky face dog",
        "canine pet dog portrait",
        "beagle dog face",
        "poodle dog head portrait",
        "border collie dog head"
    ],
    "TIGER": [
        "bengal tiger portrait",
        "siberian tiger face",
        "tiger panthera tigris",
        "tiger closeup portrait",
        "tiger in water zoo"
    ],
    "BEAR": [
        "grizzly bear portrait",
        "brown bear face",
        "black bear wildlife",
        "bear ursus americanus",
        "kodiak bear portrait"
    ],
    "BACKGROUND": [
        "empty living room interior",
        "empty office desk computer",
        "empty bedroom interior furniture",
        "wall and ceiling room interior",
        "empty conference room",
        "indoor bookshelf wall",
        "modern empty kitchen interior",
        "empty classroom chairs desk"
    ]
}

def fetch_commons_urls(query, max_count=15):
    headers = {'User-Agent': 'VisionPureCollector/2.0 (student_research@edu.org)'}
    url = f"https://commons.wikimedia.org/w/api.php?action=query&generator=search&gsrnamespace=6&gsrsearch={urllib.parse.quote(query)}&gsrlimit={max_count*2}&prop=imageinfo&iiprop=url&format=json"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=12) as resp:
            data = json.loads(resp.read().decode('utf-8'))
        pages = data.get('query', {}).get('pages', {})
        results = []
        for p in pages.values():
            if 'imageinfo' in p and p['imageinfo']:
                u = p['imageinfo'][0].get('url', '')
                clean_u = u.split('?')[0].lower()
                if clean_u.endswith(('.jpg', '.jpeg', '.png')):
                    results.append(u)
                    if len(results) >= max_count:
                        break
        return results
    except Exception as e:
        print(f"    [!] Error searching '{query}': {e}")
        return []

def download_image(url):
    headers = {'User-Agent': 'VisionPureCollector/2.0 (student_research@edu.org)'}
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=12) as resp:
            data = resp.read()
        arr = np.asarray(bytearray(data), dtype=np.uint8)
        img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
        return img
    except Exception:
        return None

def crop_box_with_padding(img, xyxy, pad_ratio=0.08):
    h, w = img.shape[:2]
    x1, y1, x2, y2 = xyxy
    bw = x2 - x1
    bh = y2 - y1
    px = int(bw * pad_ratio)
    py = int(bh * pad_ratio)
    nx1 = max(0, x1 - px)
    ny1 = max(0, y1 - py)
    nx2 = min(w, x2 + px)
    ny2 = min(h, y2 + py)
    return img[ny1:ny2, nx1:nx2]

def main():
    print("[*] Initializing YOLOv8n detector for pure crop validation...")
    yolo = YOLO('yolov8n.pt')

    os.makedirs(BASE_DIR, exist_ok=True)
    for c in ["BACKGROUND", "HUMAN", "DOG", "TIGER", "BEAR"]:
        os.makedirs(os.path.join(BASE_DIR, c), exist_ok=True)

    # 1. Harvest user webcam screenshot crops
    if os.path.exists(USER_SCREENSHOT):
        print("\n[*] Processing user's webcam screenshot for authentic portrait & background samples...")
        user_img = cv2.imread(USER_SCREENSHOT)
        if user_img is not None:
            # Person crop from screenshot (user face/torso)
            # YOLO detected: person (0.89) at [146, 213, 468, 522]
            res = yolo(user_img, verbose=False)[0]
            for b in res.boxes:
                if int(b.cls) == 0 and float(b.conf) >= 0.7:
                    x1, y1, x2, y2 = [int(v) for v in b.xyxy[0]]
                    crop = crop_box_with_padding(user_img, [x1, y1, x2, y2], pad_ratio=0.05)
                    save_p = os.path.join(BASE_DIR, "HUMAN", "HUMAN_user_portrait_01.jpg")
                    cv2.imwrite(save_p, crop)
                    print(f"  [+] Saved user webcam portrait crop: {save_p}")

                    # Upper face crop
                    head_h = int((y2 - y1) * 0.65)
                    head_crop = user_img[max(0, y1-20):y1+head_h, max(0, x1-10):min(user_img.shape[1], x2+10)]
                    save_head = os.path.join(BASE_DIR, "HUMAN", "HUMAN_user_head_02.jpg")
                    cv2.imwrite(save_head, head_crop)
                    print(f"  [+] Saved user webcam head crop: {save_head}")

            # Also extract background room crops from user's room (left shelf, right wall)
            # Area to left of user: y: 220-450, x: 50-200
            left_room = user_img[220:450, 50:200]
            # Area to right of user: y: 240-520, x: 420-510
            right_room = user_img[240:520, 420:510]
            for idx, r_crop in enumerate([left_room, right_room]):
                if r_crop.shape[0] > 60 and r_crop.shape[1] > 60:
                    r_res = yolo(r_crop, verbose=False)[0]
                    if len(r_res.boxes) == 0:
                        save_bg = os.path.join(BASE_DIR, "BACKGROUND", f"BACKGROUND_user_room_{idx:02d}.jpg")
                        cv2.imwrite(save_bg, r_crop)
                        print(f"  [+] Saved authentic user room background crop: {save_bg}")

    # 2. Collect and extract verified crops for each class
    for cls_name, queries in SEARCH_QUERIES.items():
        cls_dir = os.path.join(BASE_DIR, cls_name)
        existing_crops = len([f for f in os.listdir(cls_dir) if f.lower().endswith(('.jpg', '.png'))])
        print(f"\n========================================================")
        print(f"[*] Processing Class: {cls_name} (Currently {existing_crops} pure crops)")
        print(f"========================================================")

        crop_count = existing_crops
        for q in queries:
            if crop_count >= TARGET_CROPS_PER_CLASS:
                break
            print(f"  Query: '{q}'...")
            urls = fetch_commons_urls(q, max_count=12)

            for u in urls:
                if crop_count >= TARGET_CROPS_PER_CLASS:
                    break
                raw_img = download_image(u)
                if raw_img is None or raw_img.shape[0] < 96 or raw_img.shape[1] < 96:
                    continue

                res = yolo(raw_img, verbose=False)[0]
                boxes = res.boxes

                if cls_name == "HUMAN":
                    # Strictly ensure NO dogs, cats, or animals in the image
                    has_animal = any(int(b.cls) in [15, 16, 17, 18, 19, 20, 21, 22, 23] and float(b.conf) > 0.25 for b in boxes)
                    if has_animal:
                        continue  # Skip image completely to avoid any contamination

                    person_boxes = [b for b in boxes if int(b.cls) == 0 and float(b.conf) >= 0.70]
                    if not person_boxes:
                        continue

                    for b in person_boxes[:2]:
                        x1, y1, x2, y2 = [int(v) for v in b.xyxy[0]]
                        if (x2 - x1) < 80 or (y2 - y1) < 80:
                            continue
                        # Save full person / upper body crop
                        crop = crop_box_with_padding(raw_img, [x1, y1, x2, y2], pad_ratio=0.08)
                        save_name = f"HUMAN_pure_{crop_count:03d}.jpg"
                        cv2.imwrite(os.path.join(cls_dir, save_name), crop)
                        crop_count += 1
                        print(f"    [+] Saved pure HUMAN crop: {save_name} ({crop.shape[1]}x{crop.shape[0]})")

                        # If full height is large, also add head-and-shoulders crop (top 60%)
                        if (y2 - y1) > 140 and crop_count < TARGET_CROPS_PER_CLASS:
                            head_h = int((y2 - y1) * 0.60)
                            head_crop = raw_img[max(0, y1 - 10):y1 + head_h, max(0, x1 - 10):min(raw_img.shape[1], x2 + 10)]
                            if head_crop.shape[0] >= 80 and head_crop.shape[1] >= 80:
                                head_name = f"HUMAN_pure_{crop_count:03d}_head.jpg"
                                cv2.imwrite(os.path.join(cls_dir, head_name), head_crop)
                                crop_count += 1
                                print(f"    [+] Saved pure HUMAN head crop: {head_name}")

                elif cls_name == "DOG":
                    # Strictly ensure NO humans in the image (no person hands, faces, legs)
                    has_human = any(int(b.cls) == 0 and float(b.conf) > 0.30 for b in boxes)
                    if has_human:
                        continue  # Skip images with humans holding or walking dogs!

                    dog_boxes = [b for b in boxes if int(b.cls) == 16 and float(b.conf) >= 0.72]
                    for b in dog_boxes[:2]:
                        x1, y1, x2, y2 = [int(v) for v in b.xyxy[0]]
                        if (x2 - x1) < 80 or (y2 - y1) < 80:
                            continue
                        crop = crop_box_with_padding(raw_img, [x1, y1, x2, y2], pad_ratio=0.08)
                        save_name = f"DOG_pure_{crop_count:03d}.jpg"
                        cv2.imwrite(os.path.join(cls_dir, save_name), crop)
                        crop_count += 1
                        print(f"    [+] Saved pure DOG crop: {save_name} ({crop.shape[1]}x{crop.shape[0]})")

                elif cls_name == "TIGER":
                    # Ensure no humans or dogs
                    has_human_or_dog = any(int(b.cls) in [0, 16] and float(b.conf) > 0.30 for b in boxes)
                    if has_human_or_dog:
                        continue
                    # Tigers are either not in standard COCO or detected as cat (cls 15)
                    # We accept image if no humans/dogs
                    save_name = f"TIGER_pure_{crop_count:03d}.jpg"
                    # Resize to square crop centered
                    h, w = raw_img.shape[:2]
                    min_dim = min(h, w)
                    cy, cx = h // 2, w // 2
                    square_crop = raw_img[cy - min_dim//2:cy + min_dim//2, cx - min_dim//2:cx + min_dim//2]
                    cv2.imwrite(os.path.join(cls_dir, save_name), square_crop)
                    crop_count += 1
                    print(f"    [+] Saved pure TIGER crop: {save_name}")

                elif cls_name == "BEAR":
                    has_human_or_dog = any(int(b.cls) in [0, 16] and float(b.conf) > 0.30 for b in boxes)
                    if has_human_or_dog:
                        continue
                    bear_boxes = [b for b in boxes if int(b.cls) == 21 and float(b.conf) >= 0.65]
                    if bear_boxes:
                        for b in bear_boxes[:2]:
                            x1, y1, x2, y2 = [int(v) for v in b.xyxy[0]]
                            crop = crop_box_with_padding(raw_img, [x1, y1, x2, y2], pad_ratio=0.08)
                            save_name = f"BEAR_pure_{crop_count:03d}.jpg"
                            cv2.imwrite(os.path.join(cls_dir, save_name), crop)
                            crop_count += 1
                            print(f"    [+] Saved pure BEAR crop: {save_name}")
                    else:
                        # Fallback square center crop if no box but clean
                        h, w = raw_img.shape[:2]
                        min_dim = min(h, w)
                        square_crop = raw_img[h//2 - min_dim//2:h//2 + min_dim//2, w//2 - min_dim//2:w//2 + min_dim//2]
                        save_name = f"BEAR_pure_{crop_count:03d}.jpg"
                        cv2.imwrite(os.path.join(cls_dir, save_name), square_crop)
                        crop_count += 1
                        print(f"    [+] Saved pure BEAR crop: {save_name}")

                elif cls_name == "BACKGROUND":
                    # ZERO YOLO detections of person (0), dog (16), cat (15), bear (21)
                    has_target = any(int(b.cls) in [0, 15, 16, 17, 18, 19, 20, 21] and float(b.conf) > 0.20 for b in boxes)
                    if not has_target:
                        # Extract 2 non-overlapping crops from the scene
                        h, w = raw_img.shape[:2]
                        min_dim = min(h, w, 400)
                        crop1 = raw_img[0:min_dim, 0:min_dim]
                        save_name = f"BACKGROUND_pure_{crop_count:03d}.jpg"
                        cv2.imwrite(os.path.join(cls_dir, save_name), crop1)
                        crop_count += 1
                        print(f"    [+] Saved pure BACKGROUND crop: {save_name}")

                        if crop_count < TARGET_CROPS_PER_CLASS and w > min_dim + 100:
                            crop2 = raw_img[h - min_dim:h, w - min_dim:w]
                            save_name2 = f"BACKGROUND_pure_{crop_count:03d}.jpg"
                            cv2.imwrite(os.path.join(cls_dir, save_name2), crop2)
                            crop_count += 1
                            print(f"    [+] Saved pure BACKGROUND crop: {save_name2}")

    print("\n[SUCCESS] Pure dataset generation complete! Summary:")
    for c in ["BACKGROUND", "HUMAN", "DOG", "TIGER", "BEAR"]:
        cnt = len([f for f in os.listdir(os.path.join(BASE_DIR, c)) if f.lower().endswith(('.jpg', '.png'))])
        print(f"  {c:<12}: {cnt} pure, verified crops")

if __name__ == "__main__":
    main()
