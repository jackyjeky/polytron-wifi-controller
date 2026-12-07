#!/usr/bin/env python3
"""Jack CCTV v3 — ADB screencap of Samsung camera app live preview.
Kamera HP di-blok untuk Termux (CAMERA_DISABLED by policy), TAPI jalan lewat
app kamera Samsung yang dibuka via ADB shell -> screencap = live preview.

Jalankan di Debian (proot), HP harus terkoneksi ADB:
  python3 -u /usr/local/bin/jack-cctv.py

Alur: buka app kamera (sekali) -> tiap N detik screencap -> MOG2 deteksi gerak
-> kalau ada gerakan, simpan snapshot + lapor Telegram (cooldown 60s).
"""
import subprocess, time, os, json, urllib.request
import cv2

ADB = ["adb", "-s", os.environ.get("POLYTRON_ADB_SERIAL", "")]
TMP = "/data/data/com.termux/files/home/cctv_screen.png"
SNAP = "/root/cctv_snapshots"
INTERVAL = 3
COOLDOWN = 60

BOT_TOKEN = ""
CHAT_ID = ""
for line in open("/root/.hermes/.env"):
    if line.startswith("TELEGRAM_BOT_TOKEN="):
        BOT_TOKEN = line.strip().split("=", 1)[1].strip('"\'')
    if line.startswith("TELEGRAM_ALLOWED_USERS="):
        CHAT_ID = line.strip().split("=", 1)[1].strip('"\'').split(",")[0].strip()

def adb(*args):
    try:
        return subprocess.run(ADB + list(args), capture_output=True,
                              timeout=20).stdout
    except Exception as e:
        print("[adb]", e); return b""

def telegram(text):
    if not BOT_TOKEN or not CHAT_ID:
        print("[WARN] no telegram config"); return
    d = json.dumps({"chat_id": CHAT_ID, "text": text, "parse_mode": "Markdown"}).encode()
    try:
        urllib.request.urlopen(urllib.request.Request(
            f"https://api.telegram.org/bot{BOT_TOKEN}/sendMessage",
            data=d, headers={"Content-Type": "application/json"}), timeout=15)
        print("[TG] sent")
    except Exception as e:
        print("[TG] fail:", e)

def grab():
    try:
        if os.path.exists(TMP): os.remove(TMP)
        adb("shell", "screencap", "-p", "/sdcard/cctv_screen.png")
        adb("pull", "/sdcard/cctv_screen.png", TMP)
        if not os.path.exists(TMP) or os.path.getsize(TMP) < 1000:
            return None
        return cv2.imread(TMP)
    except Exception as e:
        print("[grab]", e); return None

backsub = cv2.createBackgroundSubtractorMOG2(history=200, varThreshold=24, detectShadows=False)
warmup = [0]

def detect(img):
    if img is None: return 0, None
    small = cv2.resize(img, (640, int(img.shape[0]*640/img.shape[1])))
    fg = backsub.apply(small)
    warmup[0] += 1
    if warmup[0] < 5: return 0, None
    kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (5, 5))
    fg = cv2.morphologyEx(fg, cv2.MORPH_OPEN, kernel)
    n, labels, stats, _ = cv2.connectedComponentsWithStats(fg, 8)
    big = [stats[i, cv2.CC_STAT_AREA] for i in range(1, n) if stats[i, cv2.CC_STAT_AREA] > 900]
    out = small.copy()
    for i in range(1, n):
        if stats[i, cv2.CC_STAT_AREA] > 900:
            x, y, w, h = stats[i, :4]
            cv2.rectangle(out, (x,y), (x+w,y+h), (0,255,0), 2)
    return len(big), out

def main():
    os.makedirs(SNAP, exist_ok=True)
    # pastikan app kamera kebuka (sekali)
    print("Membuka app kamera...")
    adb("shell", "am", "start", "-n", "com.sec.android.app.camera/.Camera")
    time.sleep(4)
    last = 0
    print("CCTV v3 started (ADB screencap + MOG2). Lapor hanya saat trigger.")
    while True:
        img = grab()
        if img is None:
            print("[warn] screencap gagal - cek adb devices", flush=True)
            time.sleep(INTERVAL); continue
        n, out = detect(img)
        now = time.time()
        if n > 0 and now - last >= COOLDOWN:
            s = os.path.join(SNAP, f"trigger_{int(now)}.jpg")
            if out is not None: cv2.imwrite(s, out)
            print(f"[TRIGGER] {n} area gerak -> {s}", flush=True)
            telegram(f"🚨 *CCTV*: gerakan terdeteksi ({n} area).\n{time.strftime('%Y-%m-%d %H:%M:%S')}")
            last = now
        else:
            print(f"[scan] {n} area", flush=True)
        time.sleep(INTERVAL)

if __name__ == "__main__":
    main()
