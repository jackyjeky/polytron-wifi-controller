// ---------------------------------------------------------------------------
// secrets.h  --  NOT committed. Copy this file to secrets.h and fill it in.
//
//   copy firmware\secrets.example.h firmware\secrets.h
//
// secrets.h is listed in .gitignore. Never commit real credentials.
// ---------------------------------------------------------------------------
#ifndef POLYTRON_SECRETS_H
#define POLYTRON_SECRETS_H

// WiFi network the ESP8266 joins. 2.4 GHz only -- the ESP8266 has no 5 GHz radio.
#define POLYTRON_WIFI_SSID     "YOUR_WIFI_NAME"
#define POLYTRON_WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// Shared secret for the REST API and the OTA uploader.
// Must be at least 32 characters. Generate one:
//   python -c "import secrets; print(secrets.token_urlsafe(24))"
#define POLYTRON_API_KEY       "CHANGE_ME_TO_A_RANDOM_32_CHAR_OR_LONGER_KEY"

#endif  // POLYTRON_SECRETS_H
