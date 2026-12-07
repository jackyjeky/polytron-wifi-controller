#!/usr/bin/env python3
"""
Jack Presence Detector + IR/ADB Command Queue
=============================================
Deteksi kehadiran via ping HP daily. Kalau pulang/pergi, jalankan
antrean perintah (queue) dengan jeda antar perintah — tidak eksekusi
barengan.

TV  : dikontrol via ADB (Android TV di 192.168.1.128:5555)
AC  : dikontrol via HTTP ke NodeMCU (192.168.1.21)

Copy ke Debian HP: /usr/local/bin/jack-presence.py
"""

import subprocess
import shutil
import time
import os
import json
import urllib.request

# ================= KONFIGURASI =================
# Salin config.example.py menjadi config.py di folder yang sama, lalu isi.
# Alternatif: set environment variable (lihat config.example.py).
try:
    from config import IP_DAILY, IP_TV_ADB, IP_NODEMCU, API_KEY  # noqa: F401
except ImportError:
    IP_DAILY   = os.environ.get("POLYTRON_IP_DAILY", "")
    IP_TV_ADB  = os.environ.get("POLYTRON_IP_TV_ADB", "")
    IP_NODEMCU = os.environ.get("POLYTRON_IP_NODEMCU", "")
    API_KEY    = os.environ.get("POLYTRON_API_KEY", "")

if not IP_NODEMCU or not API_KEY:
    raise SystemExit(
        "Konfigurasi kosong. Copy config.example.py -> config.py, "
        "atau set POLYTRON_IP_NODEMCU dan POLYTRON_API_KEY."
    )

STATE_FILE = "/root/.hermes/presence_state.txt"
CCTV_FLAG = "/root/.hermes/cctv_enabled"
CCTV_BIN = "/usr/local/bin/jack-cctv.py"
ENV_PATH   = "/root/.hermes/.env"
QUEUE_DELAY = 5.0  # jeda antar perintah dalam antrean (detik)
RETRY_COUNT = 2    # retry kalau HTTP gagal
TV_BOOT_WAIT = 20  # detik tunggu TV boot + ADB daemon (Android TV bisa lama)

BOT_TOKEN = ""
CHAT_ID   = ""

if os.path.exists(ENV_PATH):
    with open(ENV_PATH, "r") as f:
        for line in f:
            line = line.strip()
            if line.startswith("TELEGRAM_BOT_TOKEN="):
                BOT_TOKEN = line.split("=", 1)[1]
            elif line.startswith("TELEGRAM_ALLOWED_USERS="):
                CHAT_ID = line.split("=", 1)[1]

# ================= TELEGRAM =================
def send_telegram(msg):
    if not BOT_TOKEN or not CHAT_ID:
        print("[TG] belum dikonfigurasi, skip.")
        return
    url = f"https://api.telegram.org/bot{BOT_TOKEN}/sendMessage"
    try:
        data = json.dumps({
            "chat_id": CHAT_ID, "text": msg, "parse_mode": "Markdown"
        }).encode()
        req = urllib.request.Request(url, data=data,
              headers={"Content-Type": "application/json"}, method="POST")
        with urllib.request.urlopen(req, timeout=10):
            pass
    except Exception as e:
        print(f"[TG] Gagal kirim: {e}")

# ================= HELPER =================
def get_state():
    if os.path.exists(STATE_FILE):
        with open(STATE_FILE, "r") as f:
            return f.read().strip()
    return "AWAY"

def set_state(state):
    os.makedirs(os.path.dirname(STATE_FILE), exist_ok=True)
    with open(STATE_FILE, "w") as f:
        f.write(state)

# Cron di proot cuma bawa PATH=/usr/bin:/bin, sedangkan ping & adb ada di
# Termux /usr/bin yang di-bind ke dalam proot. Cari saat import, dengan fallback
# absolut supaya presence nggak crash FileNotFoundError saat dijalankan cron.
PING_BIN = shutil.which("ping") or "/data/data/com.termux/files/usr/bin/ping"


def ping_device(ip):
    return subprocess.run(
        [PING_BIN, "-c", "1", "-W", "2", ip],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    ).returncode == 0

# ================= COMMAND QUEUE =================
class CommandQueue:
    """Antrean perintah dengan jeda antar eksekusi."""
    def __init__(self, delay=QUEUE_DELAY):
        self.queue = []
        self.delay = delay

    def add(self, name, func):
        self.queue.append((name, func))
        print(f"[QUEUE] + {name}")

    def run(self):
        if not self.queue:
            print("[QUEUE] kosong, nggak ada yang dijalankan.")
            return
        print(f"[QUEUE] Menjalankan {len(self.queue)} perintah, jeda {self.delay}s...")
        for i, (name, func) in enumerate(self.queue):
            print(f"[QUEUE] ({i+1}/{len(self.queue)}) {name}")
            try:
                func()
            except Exception as e:
                print(f"[QUEUE] ERROR di {name}: {e}")
            if i < len(self.queue) - 1:
                time.sleep(self.delay)
        self.queue.clear()
        print("[QUEUE] Selesai.")

# ================= ADB (TV) =================
def adb_keyevent(keycode):
    """Kirim keyevent ke Android TV via ADB."""
    cmd = ["adb", "-s", IP_TV_ADB, "shell", "input", "keyevent", str(keycode)]
    print(f"[ADB] {' '.join(cmd)}")
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if result.returncode != 0:
        print(f"[ADB] Gagal: {result.stderr.strip()}")
    return result.returncode == 0

def tv_ir_key(key):
    """Kirim tombol TV via IR (NodeMCU). Dipakai buat nyalain TV dulu,
    karena ADB cuma connect kalau TV已经 nyala & daemon jalan."""
    url = f"http://{IP_NODEMCU}/api/v1/tv/key"
    data = json.dumps({"key": key}).encode()
    req = urllib.request.Request(url, data=data, headers={
        "X-API-Key": API_KEY,
        "Content-Type": "application/json",
    }, method="POST")
    for attempt in range(RETRY_COUNT + 1):
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                result = json.loads(resp.read().decode())
                print(f"[IR] {key} -> OK")
                return True
        except Exception as e:
            print(f"[IR] {key} attempt {attempt+1} gagal: {e}")
            if attempt < RETRY_COUNT:
                time.sleep(1)
    return False

def adb_is_online():
    """True kalau ADB device state = device (bukan offline/unauthorized)."""
    devices = subprocess.run(["adb", "devices"], capture_output=True,
                             text=True, timeout=15).stdout
    return f"{IP_TV_ADB}\tdevice" in devices


def adb_attach():
    """Connect ADB dulu sebelum cek state.

    ADB bisa putus walaupun TV masih nyala (WiFi sleep / daemon mati).
    Kalau langsung cek 'adb devices', TV yang nyala tapi ADB-nya putus
    bakal dikira mati lalu di-toggle IR = malah mati beneran.
    """
    subprocess.run(["adb", "connect", IP_TV_ADB],
                   capture_output=True, text=True, timeout=15)
    time.sleep(2)
    return adb_is_online()


def tv_wake():
    """Nyalakan TV via IR, tapi connect+cek ADB dulu sebelum toggle."""
    if adb_attach():
        print("[TV] ADB connected -> TV sudah NYALA, skip IR toggle.")
        return True
    print("[TV] ADB tetap offline -> kirim IR Power sekali (asumsi TV mati).")
    return tv_ir_key("Power")

def adb_connect():
    """Langkah 2: connect ADB setelah TV nyala."""
    result = subprocess.run(["adb", "connect", IP_TV_ADB],
                            capture_output=True, text=True, timeout=15)
    print(f"[ADB] connect: {result.stdout.strip() or result.stderr.strip()}")
    # Cek apakah benar-benar device (bukan offline/unauthorized)
    devices = subprocess.run(["adb", "devices"], capture_output=True,
                             text=True, timeout=15).stdout
    ok = f"{IP_TV_ADB}\tdevice" in devices
    print(f"[ADB] status: {'device' if ok else 'BELUM connected'}")
    return ok

def tv_sleep():
    """Matikan TV. Cek dulu apakah TV nyala (ADB connected)."""
    if not adb_attach():
        print("[TV] ADB tetap offline -> TV kemungkinan sudah mati, skip IR.")
        return True
    print("[TV] ADB connected -> matiin via IR Power.")
    ok = tv_ir_key("Power")
    time.sleep(2)
    subprocess.run(["adb", "disconnect", IP_TV_ADB], capture_output=True, timeout=10)
    return ok

def tv_open_app(package):
    """Buka app di Android TV via ADB."""
    cmd = ["adb", "-s", IP_TV_ADB, "shell", "am", "start", "-n", package]
    print(f"[ADB] {' '.join(cmd)}")
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if result.returncode != 0:
        print(f"[ADB] Gagal buka app: {result.stderr.strip()}")
    return result.returncode == 0


def tv_tap(x, y):
    """Tap koordinat di Android TV via ADB (untuk buka playlist + play)."""
    cmd = ["adb", "-s", IP_TV_ADB, "shell", "input", "tap", str(x), str(y)]
    print(f"[ADB TAP] {' '.join(cmd)}")
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if result.returncode != 0:
        print(f"[ADB TAP] Gagal: {result.stderr.strip()}")
    return result.returncode == 0


def tv_set_volume(level):
    """Set volume TV ke level (stream 3 = MUSIC)."""
    cmd = ["adb", "-s", IP_TV_ADB, "shell", "cmd", "media_session", "volume",
           "--stream", str(3), "--set", str(level)]
    print(f"[ADB VOL] {' '.join(cmd)}")
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if result.returncode != 0:
        print(f"[ADB VOL] Gagal: {result.stderr.strip()}")
    return result.returncode == 0


def tv_open_spotify():
    """Buka Spotify (bukan launcher). Package: com.spotify.tv.android"""
    package = "com.spotify.tv.android/com.spotify.app.androidtv.MainActivity"
    return tv_open_app(package)


# ================= HTTP (AC) =================
def ac_http(payload):
    url = f"http://{IP_NODEMCU}/api/v1/ac"
    data = json.dumps(payload).encode()
    req = urllib.request.Request(url, data=data, headers={
        "X-API-Key": API_KEY,
        "Content-Type": "application/json",
    }, method="POST")
    for attempt in range(RETRY_COUNT + 1):
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                result = json.loads(resp.read().decode())
                print(f"[AC] OK: {result.get('ir_commands_attempted')}")
                return True
        except Exception as e:
            print(f"[AC] Attempt {attempt+1} gagal: {e}")
            if attempt < RETRY_COUNT:
                time.sleep(1)
    return False

def cctv_set(enabled):
    """CCTV nyala HANYA saat status AWAY. Flag 0 = standby, 1 = aktif."""
    os.makedirs(os.path.dirname(CCTV_FLAG), exist_ok=True)
    with open(CCTV_FLAG, "w") as f:
        f.write("1" if enabled else "0")
    if not enabled:
        # Jangan pkill -f: wrapper proot ikut mengandung nama script.
        out = subprocess.run(["ps", "-eo", "pid=", "args="],
                             capture_output=True, text=True).stdout
        for line in out.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2 and parts[1].strip() == f"python3 -u {CCTV_BIN}":
                try:
                    os.kill(int(parts[0]), 15)
                except Exception:
                    pass
        print("[CCTV] HOME -> flag=0, proses dihentikan.")
    else:
        print("[CCTV] AWAY -> flag=1, cron akan start dalam <=1 menit.")


def ac_get_state():
    """Baca flag tracking AC dari NodeMCU. TANPA IR, tanpa efek fisik."""
    url = f"http://{IP_NODEMCU}/api/v1/status"
    req = urllib.request.Request(url, headers={"X-API-Key": API_KEY})
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            data = json.loads(resp.read().decode())
        return bool(data.get("ac_power"))
    except Exception as e:
        print(f"[AC] Gagal baca status: {e}")
        return None


def ac_set(desired_on):
    """Samakan AC ke state yang diminta.

    Toggle itu buta — kalau flag sudah sesuai, jangan kirim IR (bisa
    membalik AC yang sebenernya nyala). Kalau status nggak terbaca,
    lebih baik skip daripada menebak.
    """
    current = ac_get_state()
    if current is None:
        print("[AC] Status tidak terbaca -> skip toggle, jangan menebak.")
        return False
    if current == desired_on:
        print(f"[AC] Flag sudah {'ON' if desired_on else 'OFF'} -> skip toggle.")
        return True
    return ac_http({"power": "toggle"})


# ================= WELCOME / GOODBYE =================
def adb_connect_retry(total_wait=TV_BOOT_WAIT):
    """Retry ADB connect sampai TV benar-benar nyala & daemon jalan."""
    deadline = time.time() + total_wait
    attempt = 0
    while time.time() < deadline:
        attempt += 1
        print(f"[ADB] connect attempt {attempt}...")
        result = subprocess.run(["adb", "connect", IP_TV_ADB],
                                capture_output=True, text=True, timeout=15)
        devices = subprocess.run(["adb", "devices"], capture_output=True,
                                 text=True, timeout=15).stdout
        if f"{IP_TV_ADB}\tdevice" in devices:
            print("[ADB] CONNECTED ✓")
            return True
        time.sleep(5)
    print("[ADB] GAGAL connect setelah", total_wait, "detik.")
    return False


def welcome_home():
    print("=== Welcome Home ===")
    cctv_set(False)
    q = CommandQueue()
    # 1. Cek state TV: kalau sudah nyala, skip IR. Kalau mati, IR Power.
    q.add("TV: cek state & nyalakan via IR kalau perlu", tv_wake)
    # 2. Tunggu lama (Android TV boot bisa 15-20 detik).
    q.add(f"Tunggu {TV_BOOT_WAIT}s (TV boot + ADB daemon)",
          lambda: time.sleep(TV_BOOT_WAIT))
    # 3. Connect ADB dengan retry.
    q.add("Connect ADB (retry sampai nyala)", adb_connect_retry)
    # 4. Buka Spotify (bukan launcher), tunggu app selesai load.
    q.add("TV buka Spotify", lambda: tv_open_spotify())
    q.add(f"Tunggu 15s (app Spotify load + UI ready)",
          lambda: time.sleep(15))
    # 5. Tap playlist card "snoopy" (koordinat terbukti).
    q.add("Tap playlist card (180,462)", lambda: tv_tap(180, 462))
    # 6. Tap play (397,608).
    q.add("Tap play (397,608)", lambda: tv_tap(397, 608))
    # 7. Set volume 6 (stream 3 = MUSIC).
    q.add("Set volume 6", lambda: tv_set_volume(6))
    # 8. AC nyala paling akhir (setelah TV pasti nyala).
    q.add("AC nyala (cek status dulu)", lambda: ac_set(True))
    q.run()
    send_telegram(
        "✅ *Welcome home, Sir.*\n"
        "TV nyala (IR + ADB), Spotify buka + playlist diputar, AC nyala via NodeMCU."
    )


def goodbye_home():
    print("=== Goodbye Home ===")
    cctv_set(True)
    q = CommandQueue()
    # AC mati dulu.
    q.add("AC mati (cek status dulu)", lambda: ac_set(False))
    # TV mati via IR (state-aware).
    q.add("TV mati (IR, cek state dulu)", tv_sleep)
    q.run()
    send_telegram(
        "✅ *Goodbye, Sir.*\n"
        "AC dan TV sudah dimatikan. "
        "Smart Plug tetap di Battery Guard."
    )


# ================= MAIN LOOP =================
if __name__ == "__main__":
    if API_KEY == "GANTI_API_KEY" or len(API_KEY) < 32:
        print("=" * 60)
        print("FATAL: API_KEY belum diisi!")
        print("Edit baris API_KEY di file ini dengan API key 32 karakter")
        print("(sama seperti di firmware NodeMCU), lalu jalankan lagi.")
        print("=" * 60)
        raise SystemExit(1)

    print("Memulai Presence Detector + Queue...")
    print(f"HP: {IP_DAILY} | TV ADB: {IP_TV_ADB} | NodeMCU: {IP_NODEMCU}")
    fail_count = 0
    current_state = get_state()
    print(f"Status awal: {current_state}")
    cctv_set(current_state == "AWAY")

    while True:
        is_home = ping_device(IP_DAILY)
        if is_home:
            fail_count = 0
            if current_state == "AWAY":
                welcome_home()
                current_state = "HOME"
                set_state(current_state)
        else:
            fail_count += 1
            if fail_count >= 3 and current_state == "HOME":
                goodbye_home()
                current_state = "AWAY"
                set_state(current_state)
                fail_count = 0
        time.sleep(60)
