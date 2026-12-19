#!/usr/bin/env python3
import os
import sys
import json
import urllib.request
import urllib.parse
import cv2
import numpy as np
from ultralytics import YOLO

OUT_DIR = os.path.abspath("dataset_pure/DOG")
os.makedirs(OUT_DIR, exist_ok=True)

QUERIES = [
    "black dog lying down",
    "dog sleeping floor",
    "curled up sleeping dog",
    "black dog resting",
    "dog sitting porch",
    "black labrador lying",
    "dog sleeping couch",
    "sleeping canine portrait",
    "dog resting stairs"
]

def search_commons(query, limit=12):
    url = f"https://commons.wikimedia.org/w/api.php?action=query&generator=search&gsrnamespace=6&gsrsearch={urllib.parse.quote(query)}&gsrlimit={limit*2}&prop=imageinfo&iiprop=url&format=json"
    req = urllib.request.Request(url, headers={'User-Agent': 'DogDataCollector/2.0 (research@edu.org)'})
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.loads(resp.read().decode('utf-8'))
        pages = data.get('query', {}).get('pages', {})
        results = []
        for p in pages.values():
            if 'imageinfo' in p and p['imageinfo']:
                u = p['imageinfo'][0].get('url', '')
                clean_u = u.split('?')[0].lower()
                if clean_u.endswith(('.jpg', '.jpeg', '.png')):
                    results.append(u)
                    if len(results) >= limit:
                        break
        return results
    except Exception as e:
        print(f"  [!] Search error for '{query}': {e}")
        return []

def download_img(url):
    req = urllib.request.Request(url, headers={'User-Agent': 'DogDataCollector/2.0'})
    try:
        with urllib.request.urlopen(req, timeout=12) as resp:
            data = resp.read()
        arr = np.asarray(bytearray(data), dtype=np.uint8)
        img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
        return img
    except Exception:
        return None

def main():
    print("[*] Loading YOLOv8n to verify dog crops...")
    yolo = YOLO('yolov8n.pt')

    count = len(os.listdir(OUT_DIR))
    print(f"[*] Starting collection... Currently {count} samples in {OUT_DIR}")
    saved = 0

    for q in QUERIES:
        if saved >= 40:
            break
        print(f"[+] Searching Wikimedia Commons for: '{q}'...")
        urls = search_commons(q, limit=8)
        for u in urls:
            if saved >= 40:
                break
            img = download_img(u)
            if img is None or img.shape[0] < 80 or img.shape[1] < 80:
                continue

            # Run YOLO to find dog bbox
            res = yolo(img, verbose=False)[0]
            for box in res.boxes:
                cls_id = int(box.cls[0])
                conf = float(box.conf[0])
                # COCO class 16 is dog
                if cls_id == 16 and conf >= 0.35:
                    x1, y1, x2, y2 = [int(v) for v in box.xyxy[0]]
                    bw, bh = x2 - x1, y2 - y1
                    if bw >= 50 and bh >= 50:
                        # Add 10% padding
                        px = int(bw * 0.10)
                        py = int(bh * 0.10)
                        nx1 = max(0, x1 - px)
                        ny1 = max(0, y1 - py)
                        nx2 = min(img.shape[1], x2 + px)
                        ny2 = min(img.shape[0], y2 + py)
                        crop = img[ny1:ny2, nx1:nx2]

                        fname = f"DOG_sitting_sleep_{saved:03d}.jpg"
                        cv2.imwrite(os.path.join(OUT_DIR, fname), crop)
                        saved += 1
                        print(f"    -> Saved verified crop: {fname} ({crop.shape[1]}x{crop.shape[0]}, Conf: {conf*100:.1f}%)")
                        break

    print(f"[SUCCESS] Added {saved} new verified sitting/sleeping dog crops to {OUT_DIR}!")

if __name__ == "__main__":
    main()

