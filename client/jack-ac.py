#!/usr/bin/env python3
import sys
import requests

# --- KONFIGURASI ---
# Salin config.example.py menjadi config.py di folder yang sama, lalu isi.
# Alternatif: set environment variable (lihat config.example.py).
import os

try:
    from config import IP_NODEMCU as NODEMCU_IP, API_KEY
except ImportError:
    NODEMCU_IP = os.environ.get("POLYTRON_IP_NODEMCU", "")
    API_KEY = os.environ.get("POLYTRON_API_KEY", "")

if not NODEMCU_IP or not API_KEY:
    raise SystemExit(
        "Konfigurasi kosong. Copy config.example.py -> config.py, "
        "atau set POLYTRON_IP_NODEMCU dan POLYTRON_API_KEY."
    )
BASE_URL = f"http://{NODEMCU_IP}/api/v1"

headers = {
    "X-API-Key": API_KEY,
    "Content-Type": "application/json"
}

def main():
    if len(sys.argv) < 2:
        print("Gunakan: python jack-ac.py [on|off|status|sync_on|sync_off|temp=24|mode=cool|fan=high]")
        sys.exit(1)

    action = sys.argv[1].lower()

    try:
        if action == "status":
            res = requests.get(f"{BASE_URL}/status", headers=headers, timeout=5)
            print(res.text)
        elif action in ["sync_on", "sync_off"]:
            pwr = "on" if action == "sync_on" else "off"
            res = requests.post(f"{BASE_URL}/power/sync", headers=headers, json={"power": pwr}, timeout=5)
            print(res.text)
        elif action == "on":
            res = requests.post(f"{BASE_URL}/ac", headers=headers, json={"power": "on"}, timeout=5)
            print(res.text)
        elif action == "off":
            res = requests.post(f"{BASE_URL}/ac", headers=headers, json={"power": "off"}, timeout=5)
            print(res.text)
        elif action.startswith("temp="):
            val = int(action.split("=")[1])
            res = requests.post(f"{BASE_URL}/ac", headers=headers, json={"temperature": val}, timeout=5)
            print(res.text)
        elif action.startswith("mode="):
            val = action.split("=")[1]
            res = requests.post(f"{BASE_URL}/ac", headers=headers, json={"mode": val}, timeout=5)
            print(res.text)
        elif action.startswith("fan="):
            val = action.split("=")[1]
            res = requests.post(f"{BASE_URL}/ac", headers=headers, json={"fan": val}, timeout=5)
            print(res.text)
        else:
            print("Perintah tidak dikenal.")
    except Exception as e:
        print(f"Error: {e}")

if __name__ == "__main__":
    main()
