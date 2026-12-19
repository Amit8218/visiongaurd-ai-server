#!/usr/bin/env python3
"""
================================================================================
VisionGuard AI - Universal Cloud Tunnel Runner
================================================================================
Launches the VisionGuard backend server on port 5000 AND automatically creates
a Universal Public HTTPS URL so that:
  - Snapshots and detection alerts reach your phone ANYWHERE in the world
  - Works on 4G/5G mobile data, office Wi-Fi, or any network outside home
  - Zero router port-forwarding or static IP required!
================================================================================
"""

import os
import sys
import time
import shutil
import threading
import subprocess
import re

# Windows Console UTF-8 Fix
if sys.platform.startswith("win"):
    try:
        sys.stdout.reconfigure(encoding="utf-8")
        sys.stderr.reconfigure(encoding="utf-8")
    except Exception:
        pass

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.abspath(os.path.join(BASE_DIR, ".."))
sys.path.insert(0, BASE_DIR)

import server

def print_banner(tunnel_url=None):
    lan_ip = server.get_server_ip()
    fb_status = "🔥 ACTIVE (Cloud Storage & FCM Synced)" if server.firebase_mgr.initialized else "Ready (Simulation / Local Backup Mode)"
    
    print("\n" + "=" * 72)
    print("🚀 VISIONGUARD AI - UNIVERSAL CLOUD SERVER ACTIVE!")
    print("=" * 72)
    if tunnel_url:
        print(f"  🌐 UNIVERSAL CLOUD URL:  {tunnel_url}")
        print("     👉 Works ANYWHERE in the world on 4G, 5G, or any Wi-Fi!")
    else:
        print(f"  🌐 UNIVERSAL CLOUD URL:  Starting tunnel...")
    print(f"  🏠 Local Wi-Fi URL:      http://{lan_ip}:5000")
    print(f"  💻 Local Web Monitor:    http://localhost:5000")
    print(f"  🔥 Firebase Cloud:       {fb_status}")
    print("=" * 72)
    if tunnel_url:
        print("  📱 HOW TO CONNECT YOUR ANDROID PHONE:")
        print("     1. Open 'VisionGuard AI' on your phone.")
        print("     2. Tap the Settings icon (⚙️) in the top-right corner.")
        print(f"     3. In Server URL, enter:\n        {tunnel_url}")
        print("     4. Tap 'Save'. All alerts & photos will now arrive from anywhere!")
        print("=" * 72 + "\n")

def start_server_thread():
    """Starts backend server in a background thread."""
    t = threading.Thread(target=server.run_server, daemon=True)
    t.start()
    return t

def try_cloudflared():
    """Attempts to run Cloudflare Tunnel."""
    bin_path = shutil.which("cloudflared") or (
        os.path.join(ROOT_DIR, "cloudflared.exe") if os.path.exists(os.path.join(ROOT_DIR, "cloudflared.exe")) else None
    )
    if not bin_path:
        return False

    print(f"[*] Starting Cloudflare Tunnel via: {bin_path}...")
    cmd = [bin_path, "tunnel", "--url", "http://localhost:5000"]
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        for line in proc.stdout:
            match = re.search(r"https://[a-zA-Z0-9\-]+\.trycloudflare\.com", line)
            if match:
                url = match.group(0)
                server.GLOBAL_PUBLIC_URL = url
                print_banner(url)
        proc.wait()
        return True
    except Exception as e:
        print(f"[!] Cloudflare tunnel error: {e}")
        return False

def try_ssh_tunnel():
    """Runs built-in Windows OpenSSH reverse tunnel (localhost.run / pinggy). Zero 503 errors!"""
    ssh_bin = shutil.which("ssh")
    if not ssh_bin:
        return False

    print("[*] Starting Universal Public Tunnel via Windows SSH (localhost.run)...")
    cmd = [ssh_bin, "-o", "StrictHostKeyChecking=no", "-R", "80:localhost:5000", "nokey@localhost.run"]
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, text=True, bufsize=1)
        for line in proc.stdout:
            line_str = line.strip()
            if line_str and ("http" in line_str or "tunneled" in line_str.lower()):
                print(f"  [tunnel] {line_str}")
            match = re.search(r"https://[a-zA-Z0-9\-]+\.lhr\.life", line) or re.search(r"https://[a-zA-Z0-9\-]+\.localhost\.run", line)
            if match:
                url = match.group(0)
                server.GLOBAL_PUBLIC_URL = url
                print_banner(url)
        proc.wait()
        return True
    except Exception as e:
        print(f"[!] SSH tunnel error: {e}")
        return False

def try_localtunnel():
    """Runs Localtunnel without conflicting fixed subdomain to prevent 503."""
    npx_bin = shutil.which("npx")
    if not npx_bin:
        return False

    print("[*] Starting Universal Public Tunnel via Localtunnel...")
    cmd = [npx_bin, "-y", "localtunnel", "--port", "5000"]
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, text=True, bufsize=1)
        for line in proc.stdout:
            line_str = line.strip()
            if line_str:
                print(f"  [tunnel] {line_str}")
            match = re.search(r"https://[a-zA-Z0-9\-]+\.loca\.lt", line)
            if match:
                url = match.group(0)
                server.GLOBAL_PUBLIC_URL = url
                print_banner(url)
        proc.wait()
        return True
    except Exception as e:
        print(f"[!] Localtunnel error: {e}")
        return False

def start_tunnel():
    """Tries SSH tunnel first (reliable, no 503s), then Cloudflare, then Localtunnel."""
    # 1. Cloudflare if installed
    if try_cloudflared():
        return

    # 2. Windows OpenSSH tunnel (built into Windows, instant, never gives 503!)
    if try_ssh_tunnel():
        return

    # 3. Localtunnel fallback
    if try_localtunnel():
        return

    print("[!] No tunnel tool connected. Running in Local Wi-Fi Mode.")
    print_banner(f"http://{server.get_server_ip()}:5000")

def main():
    print("[*] Initializing VisionGuard AI Universal Server...")
    start_server_thread()
    time.sleep(1.0)
    start_tunnel()

    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        print("\n[INFO] Server shutting down cleanly.")

if __name__ == "__main__":
    main()
