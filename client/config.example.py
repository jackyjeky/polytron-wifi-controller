# ---------------------------------------------------------------------------
# config.example.py  --  NOT committed.
#
#   copy client\config.example.py client\config.py      (Windows)
#   cp    client/config.example.py client/config.py     (Linux / Termux)
#
# Every script in client/ imports this file. If it is missing, the scripts
# fall back to environment variables with the same meaning:
#
#   POLYTRON_IP_NODEMCU   IP of the ESP8266 running the firmware
#   POLYTRON_IP_TV_ADB    <host>:5555 of the Android TV
#   POLYTRON_IP_DAILY     IP of the phone used for presence detection
#   POLYTRON_API_KEY      same value as POLYTRON_API_KEY in firmware/secrets.h
# ---------------------------------------------------------------------------

IP_NODEMCU = "192.168.1.21"        # ESP8266 with the IR firmware
IP_TV_ADB  = "192.168.1.128:5555"  # Android TV reachable over ADB
IP_DAILY   = "192.168.1.6"         # phone whose presence is tracked
IP_HOST    = "192.168.1.128"       # TV host without the ADB port

API_KEY    = "CHANGE_ME_TO_THE_SAME_KEY_AS_FIRMWARE_SECRETS_H"
