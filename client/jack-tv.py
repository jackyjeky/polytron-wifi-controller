#!/usr/bin/env python3
"""Jack TV helper — state-aware, anti double-toggle.

PEMAKAIAN (di Debian HP server):
  python3 /usr/local/bin/jack-tv.py status
  python3 /usr/local/bin/jack-tv.py on     # nyala + tunggu ADB, TANPA toggle ganda
  python3 /usr/local/bin/jack-tv.py off    # mati, cek dulu biar nggak nyala
  python3 /usr/local/bin/jack-tv.py open <package/activity>   # WAJIB via ADB

ATURAN: jangan pernah kirim IR Power dua kali berturut. Power = TOGGLE.
"""
import subprocess, sys, time, json, urllib.request

# Salin config.example.py menjadi config.py di folder yang sama, lalu isi.
import os

try:
    from config import IP_TV_ADB as IP_TV, IP_HOST, IP_NODEMCU as NODEMCU, API_KEY
except ImportError:
    IP_TV = os.environ.get("POLYTRON_IP_TV_ADB", "")
    IP_HOST = IP_TV.split(":")[0] if IP_TV else ""
    NODEMCU = os.environ.get("POLYTRON_IP_NODEMCU", "")
    API_KEY = os.environ.get("POLYTRON_API_KEY", "")

if not IP_TV or not NODEMCU or not API_KEY:
    raise SystemExit(
        "Konfigurasi kosong. Copy config.example.py -> config.py, "
        "atau set POLYTRON_IP_TV_ADB / POLYTRON_IP_NODEMCU / POLYTRON_API_KEY."
    )


def adb_devices():
    try:
        return subprocess.run(["adb", "devices"], capture_output=True,
                              text=True, timeout=15).stdout
    except Exception:
        return ""


def tv_online():
    return f"{IP_TV}\tdevice" in adb_devices()


def ir_power():
    url = f"http://{NODEMCU}/api/v1/tv/key"
    data = json.dumps({"key": "Power"}).encode()
    req = urllib.request.Request(url, data=data, headers={
        "X-API-Key": API_KEY, "Content-Type": "application/json"}, method="POST")
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read().decode())


def wait_adb(seconds=25):
    end = time.time() + seconds
    while time.time() < end:
        subprocess.run(["adb", "connect", IP_TV], capture_output=True, timeout=15)
        if tv_online():
            return True
        time.sleep(5)
    return False


def cmd_status():
    req = urllib.request.Request(f"http://{NODEMCU}/api/v1/tv/status",
                                 headers={"X-API-Key": API_KEY})
    with urllib.request.urlopen(req, timeout=8) as r:
        o = json.loads(r.read().decode())
    print(json.dumps({"tv_reported": o.get("tv_power"), "adb_connected": tv_online(),
                      "adb_devices": adb_devices().strip()}, indent=2))


def cmd_on():
    if tv_online():
        print("TV sudah NYALA (ADB connected). Tidak mengirim IR — skip toggle.")
        return
    print("TV mati -> kirim SATU frame IR Power.")
    print("IR:", ir_power().get("note", "sent"))
    print("Tunggu boot + retry ADB 25 detik...")
    if wait_adb(25):
        print("HASIL: TV NYALA, ADB connected.")
    else:
        print("HASIL: IR terkirim tapi ADB belum connected.")
        print("JANGAN kirim Power lagi — itu toggle dan akan MATIKAN TV.")
        print("Cek fisik layar / coba: adb connect 192.168.1.128:5555")


def cmd_off():
    if not tv_online():
        print("ADB nggak connected -> TV kemungkinan sudah mati. Skip IR.")
        return
    print("TV nyala -> kirim SATU IR Power untuk matikan.")
    print("IR:", ir_power().get("note", "sent"))
    time.sleep(2)
    subprocess.run(["adb", "disconnect", IP_TV], capture_output=True, timeout=10)
    print("HASIL: TV dimatikan.")


def cmd_open(target):
    if not tv_online():
        print("TV belum nyala / ADB belum connected. Jalankan `jack-tv.py on` dulu.")
        sys.exit(1)
    print("Buka via ADB:", target)
    r = subprocess.run(["adb", "-s", IP_TV, "shell", "am", "start", "-n", target],
                       capture_output=True, text=True, timeout=20)
    print(r.stdout.strip() or r.stderr.strip() or "OK")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    c = sys.argv[1].lower()
    {"status": cmd_status, "on": cmd_on, "off": cmd_off}.get(c, lambda: None)()
    if c == "open" and len(sys.argv) > 2:
        cmd_open(sys.argv[2])
    elif c not in ("status", "on", "off", "open"):
        print(__doc__)
