# Polytron WiFi Controller

An ESP8266 that controls an old **Polytron** air conditioner and a **TCL** Android TV over the local network — no cloud, no vendor app, no subscription.

Total component cost: **under Rp100,000** (about USD 6). Commercial smart-home IR hubs with the same reach cost millions of rupiah.

The point was not to build another remote. It was to answer a specific question: *can a Rp100k board replace a remote control for a device whose IR protocol is not in any public database?*

---

## What it does

| Capability | Detail |
|---|---|
| AC control | Power, mode, temperature, fan speed, swing — via native Whirlpool AC framing |
| TV control | Power, volume, navigation keys — via raw IR timings recovered from a Mi Remote database |
| Web UI | Single page served from the ESP8266, works from any phone on the LAN |
| REST API | 11 JSON endpoints, `X-API-Key` header required, 32+ char key enforced |
| OTA updates | Flash new firmware over WiFi, no USB cable, password-protected |
| State tracking | Power/mode/temp survive a reboot (EEPROM) |
| Presence automation | A phone ping decides HOME vs AWAY; leaving turns the AC and TV off, coming back turns them on |
| CCTV mode | When AWAY, an Android phone's camera is captured over ADB and checked for motion; a snapshot goes to Telegram |

---

## Hardware

| Part | Role |
|---|---|
| NodeMCU ESP8266 | Controller, WiFi, HTTP server |
| IR LED on GPIO4 (D2) | Transmitter, shared by AC and TV |
| Polytron Deluxe 2 / PAC 05VH | The AC being controlled |
| TCL 32S41B (Android TV) | The TV, also reachable over ADB |
| Old Android phone | Runs the presence + CCTV scripts (Termux) |

No IR receiver was needed. Nothing was opened or soldered inside either appliance — the LED simply points at them.

---

## How it works

```
        LAN
         │
   ┌─────┴──────┐          HTTP + X-API-Key          ┌────────────────┐
   │  phone /   │ ────────────────────────────────▶  │  ESP8266       │
   │  browser   │ ◀────────────────────────────────  │  web UI + API  │
   └────────────┘                                    └───────┬────────┘
                                                             │ IR LED
                                          ┌──────────────────┴───────────┐
                                          ▼                              ▼
                                   ┌─────────────┐                ┌─────────────┐
                                   │  Polytron   │                │  TCL TV     │
                                   │  AC         │                │             │
                                   └─────────────┘                └─────────────┘
                                                             ▲
                                          ADB :5555 ─────────┘
                                          │
                              ┌───────────┴────────────┐
                              │ presence daemon (py)   │
                              │ ping phone → HOME/AWAY │
                              └────────────────────────┘
```

AC commands go through `IRWhirlpoolAc` from [IRremoteESP8266](https://github.com/crankyoldgit/IRremoteESP8266). TV commands are raw microsecond arrays — that TV's remote is not a standard NEC frame, so the waveform is replayed verbatim from `firmware/tcl_timings.h`.

---

## API

All endpoints require `X-API-Key`. Bodies are JSON.

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/` | Web UI |
| `GET` | `/api/v1/status` | AC + TV state, network info |
| `POST` | `/api/v1/ac` | `{power, mode, temperature, fan, swing, force}` |
| `POST` | `/api/v1/ac/swingprobe` | Cycle swing settings to find the one the unit accepts |
| `GET` | `/api/v1/tv/status` | TV power and volume, as tracked |
| `POST` | `/api/v1/tv/key` | Send a named TV key |
| `POST` | `/api/v1/tv/raw` | Probe an arbitrary 32-bit NEC frame |
| `POST` | `/api/v1/tv/sendraw` | Send a raw microsecond timing array |
| `POST` | `/api/v1/arrival` | Trigger the arrival routine (AC + TV on, in sequence) |
| `POST` | `/api/v1/power/sync` | Re-sync tracked power state with reality |
| `POST` | `/api/v1/tv/sync` | Same, for the TV |
| `POST` | `/api/v1/power/retry` | Re-send the last power frame |

`force: true` makes the firmware emit an IR frame even when the requested value already matches the tracked state. Without it, a stateless button ("set 24 °C") would do nothing if the AC already believed it was at 24 °C.

---

## Setup

### Firmware

```bash
# 1. credentials live outside the repository
cp firmware/secrets.example.h firmware/secrets.h
#    then fill in POLYTRON_WIFI_SSID, POLYTRON_WIFI_PASSWORD, POLYTRON_API_KEY
#    (API key: python -c "import secrets; print(secrets.token_urlsafe(24))")

# 2. libraries
arduino-cli lib install "IRremoteESP8266" "ArduinoJson"

# 3. build and flash
arduino-cli compile --fqbn esp8266:esp8266:nodemcu firmware
arduino-cli upload  --fqbn esp8266:esp8266:nodemcu --port /dev/ttyUSB0 firmware
```

`secrets.h` is git-ignored. The web UI receives the API key at request time — it is substituted into the page on the device, so the key never appears in the source tree.

### Client scripts

```bash
cp client/config.example.py client/config.py   # same API key as secrets.h
pip install requests
python client/jack-ac.py status
python client/jack-ac.py temp=24
python client/jack-tv.py open com.spotify.music
```

`client/jack-presence.py` runs as a long-lived daemon on the phone (or any always-on Linux box):

```bash
POLYTRON_IP_NODEMCU=192.168.1.21 POLYTRON_API_KEY=... python client/jack-presence.py
```

It pings the "daily" phone every few seconds. On a HOME→AWAY transition it runs a queue with a 5-second gap between actions, because the AC and the TV both need the IR LED and firing two frames back-to-back drops one of them.

---

## Three things that were genuinely hard

**1. The AC protocol was not in any database.** Polytron does not publish IR codes, and no public dump lists the PAC 05VH. The working profile turned out to be Whirlpool's (`DG11J13A`), reached by trying candidate protocols and watching for an audible beep. The repository keeps a `swingprobe` endpoint for exactly this reason: swing has several encodings and only one makes the louver move.

**2. The TV's remote is not NEC — and the first NEC implementation was subtly wrong.** The TV ignored every "correct" 32-bit frame. Two separate problems: the TV uses raw timings rather than a decoded protocol, and the legacy helper built frames as `[addr][addr][cmd][~cmd]` instead of the NEC-standard `[addr][~addr][cmd][~cmd]`. A single wrong byte in the second position is enough for a receiver to silently discard the frame. Documented in the probe notes, fixed in V4.2.

**3. Power is a toggle, not a state.** Neither appliance accepts "turn on" — only "toggle". So the firmware tracks state in EEPROM and refuses to send a power frame when it already believes the device is in the requested state, unless `force` is set. Get this wrong and the AC turns *on* when you ask it to turn *off*.

---

## Repository layout

```
firmware/
  Polytron_WiFi_Controller_V4_2_Optimized.ino   ~1,430 lines: web UI, REST API, IR, OTA, EEPROM
  tcl_timings.h                                 raw IR timing arrays for every TV key
  secrets.example.h                             template — copy to secrets.h
client/
  jack-ac.py          CLI for the AC API
  jack-tv.py          CLI for the TV, state-aware so power is never toggled twice
  jack-presence.py    presence daemon: ping → HOME/AWAY → command queue
  jack-cctv.py        ADB screencap + OpenCV motion detection + Telegram alert
  config.example.py   template — copy to config.py
termux/
  install-termux.sh   one-shot setup for the phone
```

---

## Limitations

- **Single household, single device.** There is no account system; the API key is the only auth, and it is shared by every client.
- **State tracking is a belief, not a measurement.** If someone uses the physical remote, the firmware does not know. `/power/sync` exists for that.
- **The TV is controlled by replaying one remote's waveform.** A different TCL model will not respond.
- **The ESP8266 is HTTP only.** Traffic is plaintext on the LAN. Do not expose this port to the internet.
- **The CCTV path needs a phone with ADB enabled** (no root required), and it is deliberately crude: screenshot diffing, not a real NVR.

---

## License

MIT — see [LICENSE](LICENSE).
