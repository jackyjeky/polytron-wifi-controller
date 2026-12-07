#!/data/data/com.termux/files/usr/bin/bash
# ============================================================
# POLYTRON PRESENCE — ONE-CLICK INSTALLER UNTUK TERMUX
# Copy seluruh isi file ini, paste di Termux HP, tekan Enter.
# ============================================================

set -e

echo "============================================"
echo "  INSTALLER PRESENCE - POLYTRON KOS"
echo "============================================"
echo ""

# 0. Konfigurasi (disimpan di ~/.polytron_env, mode 600)
CONF="$HOME/.polytron_env"
[ -f "$CONF" ] && . "$CONF"

ask() {  # ask <var> <prompt> <default>
    local cur
    eval "cur=\$$1"
    read -r -p "$2 [${cur:-$3}]: " _in
    eval "$1=\"\${_in:-\${cur:-$3}}\""
}
ask POLYTRON_IP_NODEMCU "IP NodeMCU (AC controller)" "192.168.1.21"
ask POLYTRON_IP_TV_ADB  "ADB TV (host:5555)"         "192.168.1.128:5555"
ask POLYTRON_IP_DAILY   "IP HP daily (buat ping)"    "192.168.1.6"
read -r -s -p "API key (sama dengan POLYTRON_API_KEY di secrets.h): " POLYTRON_API_KEY
echo ""
[ -n "$POLYTRON_API_KEY" ] || { echo "API key kosong, batal."; exit 1; }

umask 077
cat > "$CONF" <<EOF
POLYTRON_IP_NODEMCU=$POLYTRON_IP_NODEMCU
POLYTRON_IP_TV_ADB=$POLYTRON_IP_TV_ADB
POLYTRON_IP_DAILY=$POLYTRON_IP_DAILY
POLYTRON_API_KEY=$POLYTRON_API_KEY
EOF
umask 022
export POLYTRON_IP_NODEMCU POLYTRON_IP_TV_ADB POLYTRON_IP_DAILY POLYTRON_API_KEY
echo "Konfigurasi disimpan di $CONF"
echo ""

# 1. Install dependencies
echo "[1/5] Install dependencies..."
pkg update -y >/dev/null 2>&1 || true
pkg install -y python python-requests termux-api openssh >/dev/null 2>&1

# 2. Pasang ADB (download statis, nggak perlu root)
echo "[2/5] Siapkan ADB..."
if ! command -v adb >/dev/null 2>&1; then
    pkg install -y android-tools >/dev/null 2>&1 || true
fi

# 3. Tulis script presence
echo "[3/5] Tulis jack-presence.py..."
mkdir -p /data/data/com.termux/files/home/bin

cat > /data/data/com.termux/files/home/bin/jack-presence.py << 'PYEOF'
#!/usr/bin/env python3
"""Jack Presence Detector + IR/ADB Command Queue (_termux edition)."""
import subprocess, time, os, json, urllib.request

IP_DAILY   = os.environ.get("POLYTRON_IP_DAILY", "")
IP_TV_ADB  = os.environ.get("POLYTRON_IP_TV_ADB", "")
IP_NODEMCU = os.environ.get("POLYTRON_IP_NODEMCU", "")
API_KEY    = os.environ.get("POLYTRON_API_KEY", "")

if not IP_NODEMCU or not API_KEY:
    raise SystemExit("Set POLYTRON_IP_NODEMCU dan POLYTRON_API_KEY dulu.")

STATE_FILE = os.path.expanduser("~/.presence_state")
QUEUE_DELAY = 5.0
TV_BOOT_WAIT = 20
RETRY_COUNT = 2

def send_telegram(msg):
    # Di Termux, notifikasi pakai termux-toast (opsional)
    try:
        subprocess.run(["termux-toast", msg], capture_output=True, timeout=5)
    except Exception:
        pass

def get_state():
    if os.path.exists(STATE_FILE):
        with open(STATE_FILE) as f: return f.read().strip()
    return "AWAY"

def set_state(s):
    with open(STATE_FILE, "w") as f: f.write(s)

def ping(ip):
    return subprocess.run(["ping","-c","1","-W","2",ip],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0

class Queue:
    def __init__(self): self.q=[]
    def add(self,n,f): self.q.append((n,f)); print(f"[Q] + {n}")
    def run(self):
        for i,(n,f) in enumerate(self.q):
            print(f"[Q] ({i+1}/{len(self.q)}) {n}")
            try: f()
            except Exception as e: print(f"[Q] ERR {n}: {e}")
            if i < len(self.q)-1: time.sleep(QUEUE_DELAY)
        self.q=[]

def ir_key(key):
    url=f"http://{IP_NODEMCU}/api/v1/tv/key"
    data=json.dumps({"key":key}).encode()
    req=urllib.request.Request(url,data=data,headers={
        "X-API-Key":API_KEY,"Content-Type":"application/json"},method="POST")
    for a in range(RETRY_COUNT+1):
        try:
            with urllib.request.urlopen(req,timeout=10) as r:
                print(f"[IR] {key} OK"); return True
        except Exception as e:
            print(f"[IR] {key} attempt {a+1}: {e}")
            if a<RETRY_COUNT: time.sleep(1)
    return False

def adb_devices():
    try:
        return subprocess.run(["adb","devices"],capture_output=True,text=True,timeout=15).stdout
    except Exception: return ""

def tv_wake():
    if f"{IP_TV_ADB}\tdevice" in adb_devices():
        print("[TV] sudah nyala (ADB connected), skip IR"); return
    print("[TV] mati -> IR Power"); ir_key("Power")

def adb_connect_retry(wait=TV_BOOT_WAIT):
    end=time.time()+wait
    while time.time()<end:
        subprocess.run(["adb","connect",IP_TV_ADB],capture_output=True,timeout=15)
        if f"{IP_TV_ADB}\tdevice" in adb_devices():
            print("[ADB] CONNECTED"); return True
        time.sleep(5)
    print("[ADB] GAGAL"); return False

def tv_sleep():
    if f"{IP_TV_ADB}\tdevice" not in adb_devices():
        print("[TV] sudah mati, skip"); return
    ir_key("Power"); time.sleep(2)
    subprocess.run(["adb","disconnect",IP_TV_ADB],capture_output=True,timeout=10)

def open_app():
    subprocess.run(["adb","-s",IP_TV_ADB,"shell","am","start","-n",
        "com.google.android.tv.launcher/.LauncherActivity"],capture_output=True,timeout=15)

def ac(payload):
    req=urllib.request.Request(f"http://{IP_NODEMCU}/api/v1/ac",
        data=json.dumps(payload).encode(),headers={
        "X-API-Key":API_KEY,"Content-Type":"application/json"},method="POST")
    for a in range(RETRY_COUNT+1):
        try:
            with urllib.request.urlopen(req,timeout=10) as r:
                print("[AC] OK"); return True
        except Exception as e:
            print(f"[AC] attempt {a+1}: {e}")
            if a<RETRY_COUNT: time.sleep(1)
    return False

def welcome():
    print("=== WELCOME HOME ===")
    q=Queue()
    q.add("TV cek state & nyala (IR)",tv_wake)
    q.add(f"Tunggu {TV_BOOT_WAIT}s boot",lambda:time.sleep(TV_BOOT_WAIT))
    q.add("ADB connect retry",adb_connect_retry)
    q.add("Buka launcher",open_app)
    q.add("AC nyala",lambda:ac({"power":"toggle"}))
    q.run(); send_telegram("Welcome home, Sir. TV+AC nyala.")

def goodbye():
    print("=== GOODBYE HOME ===")
    q=Queue()
    q.add("AC mati",lambda:ac({"power":"toggle"}))
    q.add("TV mati (IR)",tv_sleep)
    q.run(); send_telegram("Goodbye, Sir. AC+TV mati.")

if __name__=="__main__":
    print("Presence Detector started")
    state=get_state(); fails=0
    while True:
        if ping(IP_DAILY):
            fails=0
            if state=="AWAY":
                welcome(); state="HOME"; set_state(state)
        else:
            fails+=1
            if fails>=3 and state=="HOME":
                goodbye(); state="AWAY"; set_state(state); fails=0
        time.sleep(60)
PYEOF

chmod +x /data/data/com.termux/files/home/bin/jack-presence.py

# 4. Pasang ADB connection sekali
echo "[4/5] Connect ADB ke TV..."
adb connect "$POLYTRON_IP_TV_ADB" || true

# 5. Jalanin
echo "[5/5] Jalankan presence..."
echo ""
echo "============================================"
echo " SELESAI. Script jalan di bawah ini."
echo " Tekan CTRL+C buat stop."
echo " Untuk jalan otomatis: source $CONF di cron/systemd."
echo "============================================"
echo ""
python /data/data/com.termux/files/home/bin/jack-presence.py
