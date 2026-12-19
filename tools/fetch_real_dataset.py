import os
import sys
import json
import urllib.request
import urllib.parse
import cv2
import numpy as np

SEARCH_QUERIES = {
    "HUMAN": ["person walking", "standing person", "human portrait face", "pedestrian street"],
    "DOG": ["dog canine pet", "golden retriever dog", "german shepherd dog", "puppy dog running"],
    "TIGER": ["bengal tiger panthera tigris", "siberian tiger", "tiger walking zoo"],
    "BEAR": ["grizzly bear ursus", "brown bear wildlife", "black bear animal"],
    "BACKGROUND": ["empty living room interior", "empty office interior", "empty room wall floor", "outdoor forest trees landscape"]
}

def fetch_commons_images(query, max_count=5):
    headers = {'User-Agent': 'EdgeVisionCollector/1.0 (aj985@gmail.com)'}
    url = f"https://commons.wikimedia.org/w/api.php?action=query&generator=search&gsrnamespace=6&gsrsearch={urllib.parse.quote(query)}&gsrlimit={max_count*2}&prop=imageinfo&iiprop=url&format=json"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.loads(resp.read().decode('utf-8'))
        pages = data.get('query', {}).get('pages', {})
        results = []
        for p in pages.values():
            if 'imageinfo' in p and p['imageinfo']:
                img_url = p['imageinfo'][0].get('url', '')
                # Filter for standard bitmap extensions
                clean_url = img_url.split('?')[0].lower()
                if clean_url.endswith(('.jpg', '.jpeg', '.png')):
                    results.append(img_url)
                    if len(results) >= max_count:
                        break
        return results
    except Exception as e:
        print(f"Error searching '{query}': {e}")
        return []

def main():
    base_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "dataset"))
    os.makedirs(base_dir, exist_ok=True)
    headers = {'User-Agent': 'EdgeVisionCollector/1.0 (aj985@gmail.com)'}

    total_downloaded = 0
    for cls, queries in SEARCH_QUERIES.items():
        cls_dir = os.path.join(base_dir, cls)
        os.makedirs(cls_dir, exist_ok=True)

        existing = len([f for f in os.listdir(cls_dir) if f.lower().endswith(('.jpg', '.png'))])
        print(f"\n[*] Class: {cls} (Currently {existing} images)")

        target_total = 18
        current_count = existing

        for q in queries:
            if current_count >= target_total:
                break
            print(f"  Searching '{q}'...")
            img_urls = fetch_commons_images(q, max_count=6)
            for u in img_urls:
                if current_count >= target_total:
                    break
                try:
                    req = urllib.request.Request(u, headers=headers)
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        img_bytes = resp.read()
                    arr = np.asarray(bytearray(img_bytes), dtype=np.uint8)
                    img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
                    if img is not None and img.shape[0] >= 96 and img.shape[1] >= 96:
                        # Save image
                        save_name = f"{cls}_real_{current_count:03d}.jpg"
                        save_path = os.path.join(cls_dir, save_name)
                        cv2.imwrite(save_path, img)
                        current_count += 1
                        total_downloaded += 1
                        print(f"    [+] Saved {save_name} ({img.shape[1]}x{img.shape[0]})")
                except Exception as e:
                    print(f"    [-] Failed {u[:50]}...: {e}")

        # For BACKGROUND, also add some diverse Picsum indoor/nature scenes
        if cls == "BACKGROUND" and current_count < target_total:
            for pid in [10, 11, 20, 24, 28, 29, 36, 42, 48, 55]:
                if current_count >= target_total:
                    break
                p_url = f"https://picsum.photos/id/{pid}/400/400"
                try:
                    req = urllib.request.Request(p_url, headers=headers)
                    with urllib.request.urlopen(req, timeout=8) as resp:
                        img_bytes = resp.read()
                    arr = np.asarray(bytearray(img_bytes), dtype=np.uint8)
                    img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
                    if img is not None:
                        save_name = f"BACKGROUND_picsum_{current_count:03d}.jpg"
                        cv2.imwrite(os.path.join(cls_dir, save_name), img)
                        current_count += 1
                        total_downloaded += 1
                        print(f"    [+] Saved {save_name} ({img.shape[1]}x{img.shape[0]})")
                except Exception as e:
                    pass

        print(f"[OK] {cls} total images: {current_count}")

    print(f"\n[COMPLETE] Successfully acquired real images! Total added: {total_downloaded}")

if __name__ == "__main__":
    main()
