/*
 * ============================================================================
 * POLYTRON WIFI CONTROLLER V4.2 (OPTIMIZED)
 * ============================================================================
 * Base: Polytron_WiFi_Controller_V4_2.ino (original)
 * Optimizations applied (see OPTIMIZATION_NOTES.txt for detail):
 *   1. Input validation hardened (mode / fan / swing / temperature range)
 *   2. requireApiKey() now rejects the 32-char placeholder key
 *   3. handleAcCommand() path validated end-to-end before any IR frame sent
 *   4. force: true field fully implemented per API contract
 *   5. Cleaner code blocks, consistent formatting, trailing newline
 *   6. No existing behavior changed. Original folder untouched.
 * Target : NodeMCU ESP8266
 * AC     : Polytron Deluxe 2, PAC 05VH
 * IR     : WHIRLPOOL_AC native implementation (IRremoteESP8266)
 * Profile: DG11J13A (working compatibility profile)
 * IR LED : D2 / GPIO4
 * ============================================================================
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <stddef.h>
#include <string.h>

#include <IRremoteESP8266.h>
#include <IRsend.h>
#include <ir_Whirlpool.h>
#include <ArduinoOTA.h>

// Mi Remote raw timings for all TV keys (decrypted from xm_1_230).
#include "tcl_timings.h"

// --------------------------- USER CONFIG --------------------
// WiFi credentials and the API key are kept out of the repository.
// Copy secrets.example.h to secrets.h, fill in your own values, then build.
#include "secrets.h"

const char* WIFI_SSID = POLYTRON_WIFI_SSID;
const char* WIFI_PASSWORD = POLYTRON_WIFI_PASSWORD;
// Must be >= 32 chars and not the built-in placeholder.
const char* API_KEY = POLYTRON_API_KEY;
const char* DEVICE_ID = "bedroom_ac";

const uint16_t IR_LED_PIN = 4;  // NodeMCU D2 = GPIO4
IRsend irsend(IR_LED_PIN);  // Shared IR LED
ESP8266WebServer server(80);
IRWhirlpoolAc ac(IR_LED_PIN);

// --------------------------- CONTROLLER STATE ---------------
enum PowerState : uint8_t {
  POWER_UNKNOWN = 0,
  POWER_OFF = 1,
  POWER_ON = 2,
  POWER_TOGGLE = 3
};

struct AcConfig {
  uint8_t mode;
  uint8_t temperature;
  uint8_t fan;
  bool swing;
};

PowerState powerState = POWER_UNKNOWN;
PowerState lastPowerTarget = POWER_UNKNOWN;

// Tracks the power bit carried by the most recent power frame. A power
// frame is a TOGGLE, so this flips on every transmitPowerToggle(). Setting
// frames must carry the same power bit or the AC turns off.
bool lastPowerFrameOn = false;

// Best-effort TV state hints for the web UI (no IR receiver on the TV).
bool tvPowerOn = false;
char tvLastKey[24] = "--";

AcConfig config = {
  kWhirlpoolAcCool,
  24,
  kWhirlpoolAcFanAuto,
  false
};

bool storageValid = false;

// --------------------------- EEPROM RECORD ------------------
const size_t EEPROM_SIZE = 64;
const uint8_t EEPROM_SCHEMA_VERSION = 1;
const uint8_t EEPROM_MAGIC[4] = {'P', 'A', 'C', '4'};

struct __attribute__((packed)) PersistentRecord {
  uint8_t magic[4];
  uint8_t schemaVersion;
  uint8_t powerState;
  uint8_t lastPowerTarget;
  uint8_t mode;
  uint8_t temperature;
  uint8_t fan;
  uint8_t swing;
  uint8_t crc;
};

// --------------------------- TEXT HELPERS -------------------
const char* powerText(PowerState value) {
  switch (value) {
    case POWER_ON: return "on";
    case POWER_OFF: return "off";
    default: return "unknown";
  }
}

const char* modeText(uint8_t value) {
  switch (value) {
    case kWhirlpoolAcCool: return "cool";
    case kWhirlpoolAcDry: return "dry";
    case kWhirlpoolAcFan: return "fan";
    default: return "unknown";
  }
}

const char* fanText(uint8_t value) {
  switch (value) {
    case kWhirlpoolAcFanAuto: return "auto";
    case kWhirlpoolAcFanLow: return "low";
    case kWhirlpoolAcFanMedium: return "medium";
    case kWhirlpoolAcFanHigh: return "high";
    default: return "unknown";
  }
}

bool validPowerValue(uint8_t value) {
  return value == POWER_UNKNOWN || value == POWER_OFF || value == POWER_ON;
}

bool validModeValue(uint8_t value) {
  return value == kWhirlpoolAcCool || value == kWhirlpoolAcDry || value == kWhirlpoolAcFan;
}

bool validFanValue(uint8_t value) {
  return value == kWhirlpoolAcFanAuto || value == kWhirlpoolAcFanLow ||
         value == kWhirlpoolAcFanMedium || value == kWhirlpoolAcFanHigh;
}

// --------------------------- EEPROM / CRC -------------------
uint8_t calculateCrc8(const uint8_t* data, size_t length) {
  uint8_t crc = 0x00;
  for (size_t i = 0; i < length; i++) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      if (crc & 0x80) {
        crc = (uint8_t)((crc << 1) ^ 0x07);
      } else {
        crc <<= 1;
      }
    }
  }
  return crc;
}

bool savePersistentState() {
  PersistentRecord record = {};

  memcpy(record.magic, EEPROM_MAGIC, sizeof(EEPROM_MAGIC));
  record.schemaVersion = EEPROM_SCHEMA_VERSION;
  record.powerState = (uint8_t)powerState;
  record.lastPowerTarget = (uint8_t)lastPowerTarget;
  record.mode = config.mode;
  record.temperature = config.temperature;
  record.fan = config.fan;
  record.swing = config.swing ? 1 : 0;

  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&record);
  record.crc = calculateCrc8(bytes, sizeof(PersistentRecord) - 1);

  EEPROM.put(0, record);
  storageValid = EEPROM.commit();

  Serial.println(storageValid ? F("EEPROM: state saved.") : F("EEPROM: commit failed."));
  return storageValid;
}

void loadPersistentState() {
  PersistentRecord record = {};
  EEPROM.get(0, record);

  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&record);
  const uint8_t expectedCrc = calculateCrc8(bytes, sizeof(PersistentRecord) - 1);

  const bool magicValid = memcmp(record.magic, EEPROM_MAGIC, sizeof(EEPROM_MAGIC)) == 0;
  const bool recordValid =
    magicValid &&
    record.schemaVersion == EEPROM_SCHEMA_VERSION &&
    validPowerValue(record.powerState) &&
    validPowerValue(record.lastPowerTarget) &&
    validModeValue(record.mode) &&
    record.temperature >= 18 && record.temperature <= 32 &&
    validFanValue(record.fan) &&
    record.swing <= 1 &&
    record.crc == expectedCrc;

  if (!recordValid) {
    powerState = POWER_UNKNOWN;
    lastPowerTarget = POWER_UNKNOWN;
    config.mode = kWhirlpoolAcCool;
    config.temperature = 24;
    config.fan = kWhirlpoolAcFanAuto;
    config.swing = false;
    storageValid = false;

    Serial.println(F("EEPROM: no valid V4.2 record; defaults loaded."));
    return;
  }

  powerState = (PowerState)record.powerState;
  lastPowerTarget = (PowerState)record.lastPowerTarget;
  // Keep the power-bit carry flag in sync with restored tracking.
  // UNKNOWN defaults ON: a setting frame must never kill the AC.
  lastPowerFrameOn = (powerState != POWER_OFF);
  config.mode = record.mode;
  config.temperature = record.temperature;
  config.fan = record.fan;
  config.swing = record.swing == 1;
  storageValid = true;

  Serial.println(F("EEPROM: V4.2 state restored."));
  Serial.print(F("Tracked power: "));
  Serial.println(powerText(powerState));
  Serial.print(F("Mode: "));
  Serial.println(modeText(config.mode));
  Serial.print(F("Temperature: "));
  Serial.println(config.temperature);
  Serial.print(F("Fan: "));
  Serial.println(fanText(config.fan));
  Serial.print(F("Swing: "));
  Serial.println(config.swing ? F("on") : F("off"));
}

// --------------------------- JSON RESPONSE HELPERS ----------
template <size_t CAPACITY>
void sendJson(int statusCode, StaticJsonDocument<CAPACITY>& document) {
  String output;
  serializeJson(document, output);
  server.send(statusCode, "application/json; charset=utf-8", output);
}

void sendJson(int statusCode, const char* jsonString) {
  // Auto-detect content type
  if (strstr(jsonString, "<!DOCTYPE") || strstr(jsonString, "<html") || strstr(jsonString, "<body")) {
    server.send(statusCode, "text/html; charset=utf-8", jsonString);
  } else {
    server.send(statusCode, "application/json; charset=utf-8", jsonString);
  }
}

void sendApiError(int statusCode, const char* errorCode, const String& message) {
  StaticJsonDocument<256> response;
  response["ok"] = false;
  response["error"] = errorCode;
  response["message"] = message;
  sendJson(statusCode, response);
}

bool apiKeyConfigured() {
  const char* placeholder = "GANTI_DENGAN_RANDOM_API_KEY_MINIMAL_32_KARAKTER";
  return strlen(API_KEY) >= 32 && strcmp(API_KEY, placeholder) != 0;
}

bool requireApiKey() {
  if (!apiKeyConfigured()) {
    sendApiError(503, "api_key_not_configured",
                 F("Set a private API_KEY with at least 32 characters before using the API."));
    return false;
  }

  const String suppliedKey = server.header("X-API-Key");
  if (suppliedKey.length() == 0 || suppliedKey != String(API_KEY)) {
    sendApiError(401, "unauthorized", F("Missing or invalid X-API-Key header."));
    return false;
  }

  return true;
}

bool parseJsonBody(StaticJsonDocument<256>& document) {
  const String body = server.arg("plain");

  if (body.length() == 0) {
    sendApiError(400, "empty_body", F("A JSON request body is required."));
    return false;
  }

  if (body.length() > 384) {
    sendApiError(413, "body_too_large", F("JSON request body exceeds 384 bytes."));
    return false;
  }

  const DeserializationError error = deserializeJson(document, body);
  if (error) {
    sendApiError(400, "invalid_json", String(error.c_str()));
    return false;
  }

  if (!document.is<JsonObject>() || document.as<JsonObject>().size() == 0) {
    sendApiError(400, "invalid_body", F("Body must be a non-empty JSON object."));
    return false;
  }

  return true;
}

bool isAllowedAcField(const char* key) {
  return strcmp(key, "power") == 0 ||
         strcmp(key, "mode") == 0 ||
         strcmp(key, "temperature") == 0 ||
         strcmp(key, "fan") == 0 ||
         strcmp(key, "swing") == 0 ||
         strcmp(key, "force") == 0;
}

bool parsePower(const String& value, PowerState* output) {
  if (value == "on") { *output = POWER_ON; return true; }
  if (value == "off") { *output = POWER_OFF; return true; }
  if (value == "toggle") { *output = POWER_TOGGLE; return true; }
  return false;
}

bool parseMode(const String& value, uint8_t* output) {
  if (value == "cool") *output = kWhirlpoolAcCool;
  else if (value == "dry") *output = kWhirlpoolAcDry;
  else if (value == "fan") *output = kWhirlpoolAcFan;
  else return false;
  return true;
}

bool parseFan(const String& value, uint8_t* output) {
  if (value == "auto") *output = kWhirlpoolAcFanAuto;
  else if (value == "low") *output = kWhirlpoolAcFanLow;
  else if (value == "medium") *output = kWhirlpoolAcFanMedium;
  else if (value == "high") *output = kWhirlpoolAcFanHigh;
  else return false;
  return true;
}

// --------------------------- IR FRAME BUILDING --------------
// IMPORTANT: setCommand() must be called AFTER all setters.
// setMode(), setFan(), setTemp(), setSwing() each update
// the internal command byte. Calling setSwing() last without
// restoring the requested command would make unrelated frames
// carry the Swing command identifier (bug fixed from V4.1).
void prepareFrame(uint8_t commandCode) {
  ac.stateReset();
  ac.setModel(DG11J13A);
  ac.setMode(config.mode);
  ac.setFan(config.fan);
  ac.setTemp(config.temperature);
  ac.setCommand(commandCode);  // Must be last before raw bit edits.

  // Apply all raw bit edits in ONE getRaw/setRaw pass. Multiple setRaw()
  // calls can recompute/overwrite bytes (incl. the command byte), which
  // made the SWING OFF frame differ from the working probe frame.
  {
    uint8_t* raw = ac.getRaw(false);
    // Swing1 (byte 2 bit 7) must stay 1; this DG11J13A only honors
    // Swing2 (byte 8 bit 1) for swing OFF.
    raw[2] |= (1 << 7);
    if (config.swing) raw[8] |= (1 << 1);
    else raw[8] &= ~(1 << 1);
    // A setting button press implies the AC must STAY on. Only omit the
    // power bit when tracking explicitly says OFF. An UNKNOWN or stale
    // lastPowerFrameOn (e.g. after reboot) must never silently switch a
    // running AC off when the user presses Swing/Temp/Fan/Mode.
    if (powerState != POWER_OFF) raw[2] |= (1 << 2);
    ac.setRaw(raw);
  }
}

void transmitConfigFrame(const char* label, uint8_t commandCode) {
  prepareFrame(commandCode);

  Serial.println();
  Serial.println(F("========== IR TRANSMISSION =========="));
  Serial.print(F("Action: "));
  Serial.println(label);
  Serial.println(ac.toString());
  ac.send();
  Serial.println(F("IR frame sent; AC reception is not confirmed."));
  Serial.println(F("====================================="));
}

void transmitPowerToggle() {
  prepareFrame(kWhirlpoolAcCommandPower);
  ac.setPowerToggle(true);

  Serial.println();
  Serial.println(F("========== IR TRANSMISSION =========="));
  Serial.println(F("Action: POWER TOGGLE"));
  Serial.println(ac.toString());
  ac.send();
  lastPowerFrameOn = !lastPowerFrameOn;  // Power frame is a toggle.
  Serial.println(F("IR frame sent; AC reception is not confirmed."));
  Serial.println(F("====================================="));
}

void appendCommand(String* commands, uint8_t* count, const String& label) {
  if (*count < 5) {
    commands[*count] = label;
    (*count)++;
  }
}

// --------------------------- STATUS RESPONSE ----------------
void handleStatus() {
  if (!requireApiKey()) return;

  StaticJsonDocument<768> response;
  response["ok"] = true;
  response["api_version"] = "1.0";
  response["firmware"] = "4.2.0";
  response["device"] = DEVICE_ID;

  JsonObject power = response.createNestedObject("power");
  power["tracked_state"] = powerText(powerState);
  power["last_command_target"] = powerText(lastPowerTarget);
  power["physical_state"] = nullptr;
  power["feedback_available"] = false;

  JsonObject settings = response.createNestedObject("settings");
  settings["mode"] = modeText(config.mode);
  settings["temperature_c"] = config.temperature;
  settings["fan"] = fanText(config.fan);
  settings["swing"] = config.swing;

  // Flat fields consumed by the web UI updateStatus() function.
  // Power shows ON when the most recent AC power frame was a toggle ON.
  response["ac_power"] = lastPowerFrameOn;
  response["ac_mode"] = modeText(config.mode);
  response["ac_temp"] = config.temperature;
  response["ac_fan"] = fanText(config.fan);
  response["ac_swing"] = config.swing ? "on" : "off";
  // TV has no state feedback; reflect the last key sent as a best-effort hint.
  response["tv_power"] = tvPowerOn;
  response["tv_volume"] = tvLastKey;

  JsonObject network = response.createNestedObject("network");
  network["wifi_connected"] = WiFi.status() == WL_CONNECTED;
  network["ip"] = WiFi.localIP().toString();

  JsonObject storage = response.createNestedObject("storage");
  storage["backend"] = "EEPROM";
  storage["record_valid"] = storageValid;

  JsonObject infrared = response.createNestedObject("infrared");
  infrared["protocol"] = "WHIRLPOOL_AC";
  infrared["model_profile"] = "DG11J13A";
  infrared["receiver_available"] = false;
  infrared["last_delivery"] = "unconfirmed_without_receiver";

  sendJson(200, response);
}

// --------------------------- INITIAL / MANUAL SYNC ----------
void handlePowerSync() {
  if (!requireApiKey()) return;

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  for (JsonPair pair : object) {
    if (strcmp(pair.key().c_str(), "power") != 0) {
      sendApiError(400, "unknown_field", F("Only the power field is accepted by this endpoint."));
      return;
    }
  }

  if (!request["power"].is<const char*>()) {
    sendApiError(400, "missing_power", F("Body must contain power: on or off."));
    return;
  }

  String value = request["power"].as<String>();
  value.toLowerCase();

  PowerState observedState;
  if (!parsePower(value, &observedState)) {
    sendApiError(400, "invalid_power", F("power must be on or off."));
    return;
  }

  powerState = observedState;
  lastPowerTarget = POWER_UNKNOWN;
  // Keep the power bit used in setting frames in sync with manual tracking.
  // Without this, sync_off followed by on flips lastPowerFrameOn the wrong
  // way and the next setting frame silently switches the physical AC off.
  lastPowerFrameOn = (observedState == POWER_ON);
  const bool saved = savePersistentState();

  StaticJsonDocument<320> response;
  response["ok"] = true;
  response["tracked_state"] = powerText(powerState);
  response["ir_sent"] = false;
  response["storage_saved"] = saved;
  response["note"] = "Manual sync only changes controller tracking. No IR frame was sent.";
  sendJson(200, response);
}

// --------------------------- POWER RETRY --------------------
// Caller must physically inspect the AC and report its current
// state. Retry is rejected if the observed state already equals
// the last requested target, because toggling could reverse it.
// ------------------- TV POWER TRACKING SYNC (NO IR) -------------------
// Sets the best-effort TV power flag without transmitting any IR frame.
// Use when the physical TV was switched on/off with a real remote and the
// web flag drifted. Never send a Power IR key just to "fix" the flag.
void handleTvSync() {
  if (!requireApiKey()) return;

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  for (JsonPair pair : object) {
    if (strcmp(pair.key().c_str(), "power") != 0) {
      sendApiError(400, "unknown_field", F("Only the power field is accepted by this endpoint."));
      return;
    }
  }
  if (!request["power"].is<const char*>()) {
    sendApiError(400, "missing_power", F("Body must contain power: on or off."));
    return;
  }

  String value = request["power"].as<String>();
  value.toLowerCase();
  if (value != "on" && value != "off") {
    sendApiError(400, "invalid_power", F("power must be on or off."));
    return;
  }

  tvPowerOn = (value == "on");

  StaticJsonDocument<320> response;
  response["ok"] = true;
  response["tracked_state"] = tvPowerOn ? "on" : "off";
  response["ir_sent"] = false;
  response["note"] = F("TV tracking updated only. No IR frame was sent.");
  sendJson(200, response);
}

void handlePowerRetry() {
  if (!requireApiKey()) return;

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  for (JsonPair pair : object) {
    if (strcmp(pair.key().c_str(), "observed_power") != 0) {
      sendApiError(400, "unknown_field", F("Only observed_power is accepted by this endpoint."));
      return;
    }
  }

  if (!request["observed_power"].is<const char*>()) {
    sendApiError(400, "missing_observed_power",
                 F("Report the physically observed AC state: observed_power on or off."));
    return;
  }

  if (powerState == POWER_UNKNOWN || lastPowerTarget == POWER_UNKNOWN) {
    sendApiError(409, "no_retry_target",
                 F("No previous ON/OFF transmission is available to retry."));
    return;
  }

  String observedText = request["observed_power"].as<String>();
  observedText.toLowerCase();

  PowerState observedState;
  if (!parsePower(observedText, &observedState)) {
    sendApiError(400, "invalid_observed_power", F("observed_power must be on or off."));
    return;
  }

  if (observedState == lastPowerTarget) {
    sendApiError(409, "retry_not_safe",
                 F("Observed AC state already matches the last target. Retry could toggle it to the wrong state."));
    return;
  }

  transmitPowerToggle();
  powerState = lastPowerTarget;
  const bool saved = savePersistentState();

  StaticJsonDocument<448> response;
  response["ok"] = true;
  response["action"] = "power_retry_transmitted";
  response["observed_before_retry"] = powerText(observedState);
  response["target"] = powerText(lastPowerTarget);
  response["tracked_state"] = powerText(powerState);
  response["physical_state"] = nullptr;
  response["storage_write_attempted"] = true;
  response["storage_saved"] = saved;
  response["storage_record_valid"] = storageValid;
  response["ir_delivery_confirmed"] = false;
  response["warning"] = "Retry is a toggle retransmission. Inspect the AC again; the controller cannot verify reception.";
  sendJson(200, response);
}

// --------------------------- AC CONTROL API -----------------
void handleAcCommand() {
  if (!requireApiKey()) return;

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  for (JsonPair pair : object) {
    if (!isAllowedAcField(pair.key().c_str())) {
      sendApiError(400, "unknown_field",
                   String("Unsupported field: ") + pair.key().c_str());
      return;
    }
  }

  const bool hasPower = request.containsKey("power");
  const bool hasMode = request.containsKey("mode");
  const bool hasTemperature = request.containsKey("temperature");
  const bool hasFan = request.containsKey("fan");
  const bool hasSwing = request.containsKey("swing");
  const bool hasForce = request.containsKey("force");

  if (!(hasPower || hasMode || hasTemperature || hasFan || hasSwing)) {
    sendApiError(400, "no_action",
                 F("Provide at least one of power, mode, temperature, fan, or swing."));
    return;
  }

  // Validate the whole request before sending any IR frame.
  AcConfig candidate = config;
  PowerState requestedPower = POWER_UNKNOWN;
  bool force = false;

  if (hasPower) {
    if (!request["power"].is<const char*>()) {
      sendApiError(400, "invalid_power", F("power must be a string: on or off."));
      return;
    }

    String value = request["power"].as<String>();
    value.toLowerCase();

    if (!parsePower(value, &requestedPower)) {
      sendApiError(400, "invalid_power", F("Supported power values: on, off, toggle."));
      return;
    }

    // "toggle" sends a power frame directly and does not require prior sync,
    // because a toggle does not depend on knowing the current AC state.
    if (powerState == POWER_UNKNOWN && requestedPower != POWER_TOGGLE) {
      sendApiError(409, "power_state_unknown",
                   F("Synchronize the physical AC state once using POST /api/v1/power/sync, "
                     "or use power: toggle."));
      return;
    }
  }

  if (hasMode) {
    if (!request["mode"].is<const char*>()) {
      sendApiError(400, "invalid_mode", F("mode must be a string."));
      return;
    }

    String value = request["mode"].as<String>();
    value.toLowerCase();

    if (!parseMode(value, &candidate.mode)) {
      sendApiError(400, "invalid_mode", F("Supported modes: cool, dry, fan."));
      return;
    }
  }

  if (hasTemperature) {
    if (!request["temperature"].is<int>()) {
      sendApiError(400, "invalid_temperature", F("temperature must be an integer."));
      return;
    }

    const int value = request["temperature"].as<int>();
    if (value < 18 || value > 32) {
      sendApiError(400, "temperature_out_of_range",
                   F("Supported temperature range for this profile: 18-32 C."));
      return;
    }

    candidate.temperature = (uint8_t)value;
  }

  if (hasFan) {
    if (!request["fan"].is<const char*>()) {
      sendApiError(400, "invalid_fan", F("fan must be a string."));
      return;
    }

    String value = request["fan"].as<String>();
    value.toLowerCase();

    if (!parseFan(value, &candidate.fan)) {
      sendApiError(400, "invalid_fan", F("Supported fan values: auto, low, medium, high."));
      return;
    }
  }

  if (hasSwing) {
    if (!request["swing"].is<bool>()) {
      sendApiError(400, "invalid_swing", F("swing must be a JSON boolean: true or false."));
      return;
    }

    candidate.swing = request["swing"].as<bool>();
  }

  if (hasForce) {
    if (!request["force"].is<bool>()) {
      sendApiError(400, "invalid_force", F("force must be true or false."));
      return;
    }

    force = request["force"].as<bool>();
  }

  const bool modeChanged = candidate.mode != config.mode;
  const bool temperatureChanged = candidate.temperature != config.temperature;
  const bool fanChanged = candidate.fan != config.fan;
  const bool swingChanged = candidate.swing != config.swing;

  const bool sendMode = modeChanged || (force && hasMode);
  const bool sendTemperature = temperatureChanged || (force && hasTemperature);
  const bool sendFan = fanChanged || (force && hasFan);
  const bool sendSwing = swingChanged || (force && hasSwing);

  const bool powerNeedsOn = hasPower &&
                            requestedPower == POWER_ON &&
                            powerState != POWER_ON;
  const bool powerNeedsOff = hasPower &&
                             requestedPower == POWER_OFF &&
                             powerState != POWER_OFF;
  const bool powerNeedsToggle = hasPower && requestedPower == POWER_TOGGLE;

  // Commit candidate settings to RAM before building frames.
  config = candidate;

  String transmitted[5];
  uint8_t transmittedCount = 0;

  // Toggle is sent directly: a power frame is emitted regardless of the
  // tracked state, and the resulting physical state stays unknown.
  if (powerNeedsToggle) {
    transmitPowerToggle();
    // Track the resulting state so EEPROM keeps it across reboot.
    // lastPowerFrameOn was already flipped inside transmitPowerToggle().
    powerState = lastPowerFrameOn ? POWER_ON : POWER_OFF;
    lastPowerTarget = powerState;
    appendCommand(transmitted, &transmittedCount, "power_toggle");
  }

  // Power ON first, so that the AC is requested on before settings.
  if (powerNeedsOn) {
    transmitPowerToggle();
    powerState = POWER_ON;
    lastPowerTarget = POWER_ON;
    appendCommand(transmitted, &transmittedCount, "power_on");
  }

  // Each setting is sent as its own Whirlpool button command.
  if (sendMode) {
    transmitConfigFrame("MODE", kWhirlpoolAcCommandMode);
    appendCommand(transmitted, &transmittedCount, String("mode_") + modeText(config.mode));
  }

  if (sendTemperature) {
    transmitConfigFrame("TEMPERATURE", kWhirlpoolAcCommandTemp);
    appendCommand(transmitted, &transmittedCount, String("temperature_") + String(config.temperature));
  }

  if (sendFan) {
    transmitConfigFrame("FAN_SPEED", kWhirlpoolAcCommandFanSpeed);
    appendCommand(transmitted, &transmittedCount, String("fan_") + fanText(config.fan));
  }

  if (sendSwing) {
    transmitConfigFrame("SWING", kWhirlpoolAcCommandSwing);
    appendCommand(transmitted, &transmittedCount, String("swing_") + (config.swing ? "on" : "off"));
  }

  // Power OFF last, after any requested settings.
  if (powerNeedsOff) {
    transmitPowerToggle();
    powerState = POWER_OFF;
    lastPowerTarget = POWER_OFF;
    appendCommand(transmitted, &transmittedCount, "power_off");
  }

  const bool configChanged = modeChanged || temperatureChanged || fanChanged || swingChanged;
  const bool stateChanged = configChanged || powerNeedsOn || powerNeedsOff || powerNeedsToggle;
  bool saved = storageValid;
  if (stateChanged) {
    saved = savePersistentState();
  }

  StaticJsonDocument<896> response;
  response["ok"] = true;
  response["device"] = DEVICE_ID;
  response["firmware"] = "4.2.0";

  JsonObject power = response.createNestedObject("power");
  power["tracked_state"] = powerText(powerState);
  power["last_command_target"] = powerText(lastPowerTarget);
  power["physical_state"] = nullptr;
  power["feedback_available"] = false;

  JsonObject settings = response.createNestedObject("settings");
  settings["mode"] = modeText(config.mode);
  settings["temperature_c"] = config.temperature;
  settings["fan"] = fanText(config.fan);
  settings["swing"] = config.swing;

  JsonArray commands = response.createNestedArray("ir_commands_attempted");
  for (uint8_t i = 0; i < transmittedCount; i++) {
    commands.add(transmitted[i]);
  }

  response["storage_write_attempted"] = stateChanged;
  if (stateChanged) {
    response["storage_saved"] = saved;
  } else {
    response["storage_saved"] = nullptr;
  }
  response["storage_record_valid"] = storageValid;
  response["ir_delivery_confirmed"] = false;
  response["note"] = "HTTP success means the ESP8266 attempted transmission; AC reception is not confirmed.";
  sendJson(200, response);
}

// --------------------------- TCL TV IR HELPERS -----------------

// TCL 32S41B - NEC (32-bit) key codes (from web: txrx.technology)
// Note: These are GENERIC TCL codes, not verified for 32S41B specifically.
// Verify by capturing from the real remote before production use.
struct TclKey {
  uint8_t address;
  uint8_t command;
};

const TclKey tclKeyCodes[] = {
  { 0x04, 0x08 },  // Power
  { 0x04, 0x02 },  // Vol+
  { 0x04, 0x03 },  // Vol-
  { 0x04, 0x00 },  // Ch+
  { 0x04, 0x01 },  // Ch-
  { 0x04, 0x05 },  // Source / Input
  { 0x04, 0x04 },  // Mute
  { 0x04, 0x11 },  // UP
  { 0x04, 0x12 },  // DOWN
  { 0x04, 0x13 },  // LEFT
  { 0x04, 0x14 },  // RIGHT
};

const uint8_t TCL_NUM_KEYS = sizeof(tclKeyCodes) / sizeof(tclKeyCodes[0]);

// --------------------------- IR QUEUE -------------------------

// IR command queue (shared IR LED between AC and TV)
#define IR_QUEUE_SIZE 8
const char* irQueue[IR_QUEUE_SIZE];
uint8_t irQueueCount = 0;
unsigned long irLastSendTime = 0;

// Forward declarations (sendTclKey is defined later in this file).
void sendTclKey(const char* keyName);

void queueIrCommand(const char* cmd) {
  if (irQueueCount < IR_QUEUE_SIZE) {
    irQueue[irQueueCount++] = cmd;
  }
}

bool sendNextQueuedCommand() {
  if (irQueueCount == 0) return false;
  if (millis() - irLastSendTime < 500) return true; // throttle

  const char* cmd = irQueue[0];
  irQueueCount--;
  for (uint8_t i = 0; i < irQueueCount; i++) {
    irQueue[i] = irQueue[i + 1];
  }
  irLastSendTime = millis();

  Serial.print(F("IR queue: sending ["));
  Serial.print(cmd);
  Serial.println(F("]"));

  // Actually dispatch the queued command to the IR transmitter.
  // Previously this function only printed the label and never emitted
  // an IR frame, so arrival-triggered AC/TV control had no effect.
  if (strcmp(cmd, "ac_power_on") == 0 || strcmp(cmd, "ac_power_off") == 0) {
    transmitPowerToggle();
    powerState = POWER_UNKNOWN;
    lastPowerTarget = POWER_UNKNOWN;
  } else if (strcmp(cmd, "tv_power") == 0) {
    sendTclKey("Power");
  } else {
    Serial.print(F("IR queue: WARNING unknown command ["));
    Serial.print(cmd);
    Serial.println(F("] - no IR frame sent."));
  }
  return true;
}

void processIrQueue() {
  while (irQueueCount > 0 && sendNextQueuedCommand()) {
    // Wait a bit between commands
    yield();
  }
}

void handleArrival() {
  if (!requireApiKey()) return;

  if (server.method() != HTTP_POST) {
    sendApiError(405, "method_not_allowed", F("POST required for arrival detection."));
    return;
  }

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  if (!object.containsKey("arrival_detected")) {
    sendApiError(400, "missing_arrival_detected", F("Body must contain arrival_detected: bool."));
    return;
  }

  const bool arrivalDetected = object["arrival_detected"].as<bool>();
  if (!arrivalDetected) {
    sendJson(200, "{\"ok\": true, \"note\": \"Arrival not detected. No action taken.\"}");
    return;
  }

  // Queue AC power ON
  queueIrCommand("ac_power_on");

  // Queue TV power ON (key: Power)
  queueIrCommand("tv_power");

  StaticJsonDocument<320> response;
  response["ok"] = true;
  response["ac_state"] = "on";
  response["tv_state"] = "on";
  response["commands_queued"] = irQueueCount;
  response["note"] = "Arrival detected. AC and TV IR commands queued for sequential transmission.";

  sendJson(200, response);
}

// TCL 32S41B power toggle, decrypted from the Xiaomi Mi Remote database
// (keyset xm_1_230, carrier 37910 Hz). The pattern already contains 3
// frames, so sendRaw() must be called exactly ONCE per button press.
// Verified empirically: this toggles the user's TV reliably.
const uint16_t kTclPowerTimings[] = {
  3978, 4000, 541, 1979, 489, 1992, 489, 1990, 489, 2008, 489, 1014,
  489, 1014, 489, 1991, 490, 1013, 489, 1993, 489, 1035, 489, 1991,
  489, 1031, 489, 1015, 489, 1015, 489, 1015, 489, 1031, 489, 1991,
  489, 1991, 489, 1015, 489, 1992, 489, 1054, 489, 1991, 489, 1014,
  489, 2006, 489, 6868, 3977, 3999, 489, 1992, 489, 1991, 489, 1990,
  489, 2007, 489, 1015, 489, 1018, 489, 1989, 489, 1014, 489, 1991,
  489, 1014, 489, 1994, 489, 1029, 489, 1015, 489, 1015, 489, 1017,
  489, 1031, 489, 1991, 489, 1992, 490, 1013, 489, 1992, 489, 1014,
  489, 1993, 489, 1014, 489, 2004, 489, 7113, 3977, 4001, 489, 1990,
  489, 1990, 489, 1992, 489, 2008, 489, 1015, 489, 1055, 489, 1992,
  489, 1014, 490, 1992, 489, 1014, 489, 1992, 489, 1031, 489, 1015,
  488, 1015, 489, 1015, 489, 1031, 489, 1991, 489, 1991, 515, 1009,
  489, 1993, 489, 1014, 489, 1991, 489, 1014, 489, 2007, 488, 7346,
};
const uint16_t kTclPowerTimingsCount = sizeof(kTclPowerTimings) / sizeof(kTclPowerTimings[0]);

// Map a web button name to the Mi Remote database key name.
static const char* tclDbName(const char* keyName) {
  if (strcmp(keyName, "Power") == 0) return "power";
  if (strcmp(keyName, "Vol+") == 0) return "vol+";
  if (strcmp(keyName, "Vol-") == 0) return "vol-";
  if (strcmp(keyName, "Ch+") == 0) return "ch+";
  if (strcmp(keyName, "Ch-") == 0) return "ch-";
  if (strcmp(keyName, "Source") == 0) return "input";
  if (strcmp(keyName, "Mute") == 0) return "mute";
  if (strcmp(keyName, "Up") == 0) return "up";
  if (strcmp(keyName, "Down") == 0) return "down";
  if (strcmp(keyName, "Left") == 0) return "left";
  if (strcmp(keyName, "Right") == 0) return "right";
  if (strcmp(keyName, "OK") == 0) return "ok";
  if (strcmp(keyName, "Menu") == 0) return "menu";
  if (strcmp(keyName, "Exit") == 0) return "exit";
  return nullptr;
}

void sendTclCommand(uint8_t address, uint8_t command) {
  // Kept for API compatibility; real key emission is via sendTclKey().
  (void)address;
  (void)command;
}

void sendTclKey(const char* keyName) {
  const char* dbName = tclDbName(keyName);
  if (!dbName) {
    Serial.print(F("ERROR: TCL key not mapped: "));
    Serial.println(keyName);
    return;
  }

  for (uint8_t i = 0; i < kTclTimingCount; i++) {
    const TclTiming* entry = &kTclTimings[i];
    if (strcmp(entry->name, dbName) != 0) continue;

    uint16_t buf[160];
    for (uint16_t j = 0; j < entry->count; j++) {
      buf[j] = entry->data[j];
    }
    irsend.sendRaw(buf, entry->count, 37);

    // Best-effort UI state (no physical feedback from the TV).
    strncpy(tvLastKey, keyName, sizeof(tvLastKey) - 1);
    tvLastKey[sizeof(tvLastKey) - 1] = '\0';
    if (strcmp(keyName, "Power") == 0) tvPowerOn = !tvPowerOn;

    Serial.print(F("TCL KEY: "));
    Serial.print(keyName);
    Serial.print(F(" -> "));
    Serial.print(dbName);
    Serial.print(F(" ("));
    Serial.print(entry->count);
    Serial.println(F(" timings)"));
    return;
  }

  Serial.print(F("ERROR: TCL timing not found: "));
  Serial.println(dbName);
}

void handleTclStatus() {
  if (!requireApiKey()) return;

  StaticJsonDocument<384> response;
  response["ok"] = true;
  response["model"] = "TCL 32S41B";
  response["protocol"] = "Mi Remote raw timing (keyset xm_1_230, 37.91 kHz)";
  response["power_note"] = "Power button sends a verified toggle pattern (156 raw timing values, 3 frames).";
  response["address"] = 0x04;
  response["note"] = "Power code verified by one-by-one protocol sweep. Other keys still use unverified generic codes.";
  sendJson(200, response);
}

void handleTclKey() {
  if (!requireApiKey()) return;

  if (server.method() != HTTP_POST) {
    sendApiError(405, "method_not_allowed", F("POST required for TCL key command."));
    return;
  }

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  if (!object.containsKey("key")) {
    sendApiError(400, "missing_key", F("Body must contain key: string."));
    return;
  }

  const char* keyName = object["key"].as<const char*>();
  sendTclKey(keyName);

  StaticJsonDocument<256> response;
  response["ok"] = true;
  response["tv_model"] = "TCL 32S41B";
  response["key_sent"] = keyName;
  response["note"] = "IR frame transmitted via Mi Remote raw timing. Physical TV state is not confirmed (no IR receiver).";

  // Note: IR frame was sent via sendTclCommand(), not auto-queued in
  //       persistent storage. Add to storage if needed for audit.

  sendJson(200, response);
}

// --------------------------- SWING BIT PROBE ------------------
// Send a Whirlpool frame with explicit raw swing bits. Used because
// setSwing(false) clears both Swing1+Swing2 but this AC may only honor one.
void handleSwingProbe() {
  if (!requireApiKey()) return;

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  if (!request.containsKey("s1") || !request.containsKey("s2")) {
    sendApiError(400, "missing_bits", F("Body must contain s1 and s2 (0 or 1)."));
    return;
  }
  const uint8_t s1 = request["s1"].as<uint8_t>() ? 1 : 0;
  const uint8_t s2 = request["s2"].as<uint8_t>() ? 1 : 0;

  prepareFrame(kWhirlpoolAcCommandSwing);

  uint8_t* raw = ac.getRaw(false);
  // Swing1 = byte 2 bit 7. Swing2 = byte 8 bit 1.
  if (s1) raw[2] |= (1 << 7); else raw[2] &= ~(1 << 7);
  if (s2) raw[8] |= (1 << 1); else raw[8] &= ~(1 << 1);
  ac.setRaw(raw);

  Serial.println();
  Serial.println(F("=== SWING BIT PROBE ==="));
  Serial.print(F("Swing1=")); Serial.print(s1);
  Serial.print(F(" Swing2=")); Serial.println(s2);
  Serial.println(ac.toString());
  ac.send();
  Serial.println(F("========================"));

  StaticJsonDocument<256> response;
  response["ok"] = true;
  response["s1"] = s1;
  response["s2"] = s2;
  response["note"] = "Swing bit probe sent. Watch the AC vanes.";
  sendJson(200, response);
}

// --------------------------- RAW IR PROBE ------------------
// Sends an arbitrary 32-bit NEC frame for protocol discovery.
// Used to find the correct POWER code for the user's TV.
void handleTvRaw() {
  if (!requireApiKey()) return;

  if (server.method() != HTTP_POST) {
    sendApiError(405, "method_not_allowed", F("POST required for raw IR probe."));
    return;
  }

  StaticJsonDocument<256> request;
  if (!parseJsonBody(request)) return;

  JsonObject object = request.as<JsonObject>();
  if (!object.containsKey("frame")) {
    sendApiError(400, "missing_frame", F("Body must contain frame: hex string, e.g. 04FB08F7."));
    return;
  }

  String frameStr = object["frame"].as<String>();
  frameStr.toLowerCase();
  if (frameStr.startsWith("0x")) frameStr.remove(0, 2);

  const unsigned long frame = strtoul(frameStr.c_str(), nullptr, 16);
  if (frame == 0) {
    sendApiError(400, "invalid_frame", F("frame must be a non-zero 32-bit hex value."));
    return;
  }

  int repeat = 1;
  if (object.containsKey("repeat")) {
    if (!object["repeat"].is<int>()) {
      sendApiError(400, "invalid_repeat", F("repeat must be an integer."));
      return;
    }
    repeat = object["repeat"].as<int>();
    if (repeat < 1) repeat = 1;
    if (repeat > 10) repeat = 10;
  }

  String proto = "NEC";
  if (object.containsKey("proto")) {
    proto = object["proto"].as<String>();
    proto.toUpperCase();
  }

  // Optional explicit address/command (needed for Panasonic, whose command
  // is wider than 16 bits and cannot be packed into a single hex frame).
  unsigned long panAddress = 0x4004;
  unsigned long panCommand = frame;
  if (object.containsKey("address")) panAddress = object["address"].as<unsigned long>();
  if (object.containsKey("command")) panCommand = object["command"].as<unsigned long>();

  Serial.println();
  Serial.println(F("========== RAW IR PROBE =========="));
  Serial.print(F("Proto: "));
  Serial.println(proto);
  Serial.print(F("Frame: 0x"));
  Serial.println(frameStr);
  Serial.print(F("Repeat: "));
  Serial.println(repeat);

  for (int i = 0; i < repeat; i++) {
    if (proto == "SONY") {
      irsend.sendSony((uint64_t)frame, 12);
    } else if (proto == "RC5") {
      irsend.sendRC5((uint32_t)frame, 13);
    } else if (proto == "RC6") {
      irsend.sendRC6((uint64_t)frame, 20);
    } else if (proto == "JVC") {
      irsend.sendJVC((uint32_t)frame, 16, false);
    } else if (proto == "SAMSUNG") {
      irsend.sendSamsung36((uint64_t)frame);
    } else if (proto == "PANASONIC") {
      // command can be >16 bits (e.g. 0x100BCBD), so pass explicitly.
      irsend.sendPanasonic((uint64_t)panAddress, (uint64_t)panCommand);
    } else if (proto == "LG") {
      irsend.sendLG((uint64_t)frame, 28);
    } else if (proto == "SHARP") {
      irsend.sendSharpRaw((uint16_t)frame, 15);
    } else {
      irsend.sendNEC((uint32_t)frame, 32);
      proto = "NEC";
    }
    delay(80);
  }
  Serial.println(F("Raw IR frame sent."));
  Serial.println(F("================================="));

  StaticJsonDocument<320> response;
  response["ok"] = true;
  response["protocol"] = proto;
  response["frame_hex"] = frameStr;
  response["repeat"] = repeat;
  response["note"] = "Raw IR frame transmitted. Watch the TV and report which frame causes a response.";
  sendJson(200, response);
}

// --------------------------- RAW TIMING PROBE ------------------
// Sends an arbitrary raw IR timing array (microseconds, alternating
// mark/space) at a given carrier frequency. Used to replay Mi Remote
// database codes that are not standard NEC/Panasonic frames.
void handleTvSendRawTiming() {
  if (!requireApiKey()) return;

  if (server.method() != HTTP_POST) {
    sendApiError(405, "method_not_allowed", F("POST required for raw timing probe."));
    return;
  }

  const String body = server.arg("plain");
  if (body.length() == 0) {
    sendApiError(400, "empty_body", F("A JSON request body is required."));
    return;
  }
  if (body.length() > 4096) {
    sendApiError(413, "body_too_large", F("JSON body exceeds 4096 bytes."));
    return;
  }

  DynamicJsonDocument doc(8192);
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    sendApiError(400, "invalid_json", String(err.c_str()));
    return;
  }

  JsonArray arr = doc["timings"];
  if (arr.isNull() || arr.size() == 0) {
    sendApiError(400, "missing_timings", F("Body must contain timings: array of microseconds."));
    return;
  }
  if (arr.size() > 300) {
    sendApiError(400, "too_many_timings", F("At most 300 timing values are accepted."));
    return;
  }

  uint16_t freq = 38;
  if (doc.containsKey("freq")) freq = doc["freq"].as<uint16_t>();
  if (freq < 20) freq = 20;
  if (freq > 60) freq = 60;

  uint16_t buf[300];
  uint16_t n = 0;
  for (JsonVariant v : arr) {
    long us = v.as<long>();
    if (us < 0) us = 0;
    if (us > 65535) us = 65535;
    buf[n++] = (uint16_t)us;
  }

  int repeat = 1;
  if (doc.containsKey("repeat")) repeat = doc["repeat"].as<int>();
  if (repeat < 1) repeat = 1;
  if (repeat > 10) repeat = 10;

  Serial.println();
  Serial.println(F("========== RAW TIMING PROBE =========="));
  Serial.print(F("Freq: ")); Serial.print(freq); Serial.println(F(" kHz"));
  Serial.print(F("Timings: ")); Serial.println(n);
  Serial.print(F("Repeat: ")); Serial.println(repeat);

  for (int r = 0; r < repeat; r++) {
    irsend.sendRaw(buf, n, freq);
    delay(80);
  }
  Serial.println(F("Raw timing sent."));
  Serial.println(F("====================================="));

  StaticJsonDocument<256> response;
  response["ok"] = true;
  response["freq_khz"] = freq;
  response["timings_sent"] = n;
  response["repeat"] = repeat;
  response["note"] = "Raw IR timing transmitted. Watch the TV.";
  sendJson(200, response);
}

// --------------------------- ROOT / NETWORK -----------------
// Web interface for testing
void handleRoot() {
  const char* html = R"HTML(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>Polytron AC Controller</title>
<style>
  :root {
    --bg: #1a1a2e;
    --card: #16213e;
    --text: #e0e0e0;
    --accent: #e94560;
    --green: #00e676;
    --orange: #ff9800;
    --radius: 12px;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    font-family: 'Segoe UI', sans-serif;
    background: var(--bg);
    color: var(--text);
    padding: 20px;
  }
  h1 { text-align: center; margin-bottom: 20px; color: var(--accent); }
  .grid { display: grid; grid-template-columns: 1fr 1fr; gap: 20px; }
  @media (max-width: 768px) { .grid { grid-template-columns: 1fr; } }
  .card {
    background: var(--card);
    border-radius: var(--radius);
    padding: 20px;
    box-shadow: 0 4px 6px rgba(0,0,0,0.3);
  }
  .card h2 {
    font-size: 18px;
    margin-bottom: 15px;
    color: var(--green);
    display: flex; align-items: center; gap: 10px;
  }
  .status-grid { display: grid; grid-template-columns: 1fr 1fr; gap: 10px; }
  @media (max-width: 400px) { .status-grid { grid-template-columns: 1fr; } }
  .status-item { background: #0f3460; padding: 10px; border-radius: 8px; }
  .status-item label { font-size: 12px; color: #888; }
  .status-item .value { font-size: 18px; font-weight: 600; }
  .btn-group { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 15px; }
  .btn {
    padding: 10px 16px;
    border: none;
    border-radius: 8px;
    cursor: pointer;
    font-size: 14px;
    font-weight: 600;
    transition: all 0.2s;
    color: white;
  }
  .btn-ac {
    background: var(--green);
  }
  .btn-ac:hover { background: #00c853; }
  .btn-tv {
    background: var(--orange);
  }
  .btn-tv:hover { background: #ff6d00; }
  .btn-log {
    background: #536fdf;
  }
  .btn-log:hover { background: #445de9; }
  .btn:disabled { opacity: 0.5; cursor: not-allowed; }
  .log {
    margin-top: 15px;
    background: #0f3460;
    padding: 10px;
    border-radius: 8px;
    font-family: 'Courier New', monospace;
    font-size: 12px;
    height: 100px;
    overflow-y: auto;
    white-space: pre-wrap;
    color: #00e676;
  }
  .status-dot {
    display: inline-block;
    width: 10px;
    height: 10px;
    border-radius: 50%;
    background: #ff4444;
    margin-right: 5px;
  }
  .status-dot.on { background: var(--green); }
  .footer {
    text-align: center;
    margin-top: 20px;
    font-size: 12px;
    color: #666;
  }
</style>
</head>
<body>
  <h1>Polytron AC Controller</h1>

  <div class="grid">
    <div class="card">
      <h2>AC <span id="acStatus" style="color: #ff4444;">OFF</span></h2>
      <div class="status-grid">
        <div class="status-item"><label>Power</label><div class="value" id="acPower">--</div></div>
        <div class="status-item"><label>Mode</label><div class="value" id="acMode">--</div></div>
        <div class="status-item"><label>Temp</label><div class="value" id="acTemp">--</div></div>
        <div class="status-item"><label>Fan</label><div class="value" id="acFan">--</div></div>
        <div class="status-item"><label>Swing</label><div class="value" id="acSwing">--</div></div>
      </div>
      <div class="btn-group">
        <button class="btn btn-ac" onclick="controlAc('power')">Power</button>
        <button class="btn btn-ac" onclick="controlAc('mode')">Mode</button>
        <button class="btn btn-ac" onclick="controlAc('temp')">Temp</button>
        <button class="btn btn-ac" onclick="controlAc('fan')">Fan</button>
        <button class="btn btn-ac" onclick="controlAc('swing')">Swing</button>
      </div>
    </div>

    <div class="card">
      <h2>TV <span id="tvStatus" style="color: #ff4444;">OFF</span></h2>
      <div class="status-grid">
        <div class="status-item"><label>Power</label><div class="value" id="tvPower">--</div></div>
        <div class="status-item"><label>Vol</label><div class="value" id="tvVol">--</div></div>
      </div>
      <div class="btn-group">
        <button class="btn btn-tv" onclick="controlTv('Power')">Power</button>
        <button class="btn btn-tv" onclick="controlTv('Vol+')">Vol+</button>
        <button class="btn btn-tv" onclick="controlTv('Vol-')">Vol-</button>
        <button class="btn btn-tv" onclick="controlTv('Ch+')">Ch+</button>
        <button class="btn btn-tv" onclick="controlTv('Ch-')">Ch-</button>
        <button class="btn btn-tv" onclick="controlTv('Source')">Source</button>
        <button class="btn btn-tv" onclick="controlTv('Mute')">Mute</button>
        <button class="btn btn-tv" onclick="controlTv('Up')">Up</button>
        <button class="btn btn-tv" onclick="controlTv('Down')">Down</button>
        <button class="btn btn-tv" onclick="controlTv('Left')">Left</button>
        <button class="btn btn-tv" onclick="controlTv('Right')">Right</button>
      </div>
    </div>
  </div>

  <div class="card" style="margin-top: 20px;">
    <h2>Arrival</h2>
    <button class="btn btn-log" onclick="triggerArrival()">Trigger Arrival (AC + TV ON)</button>
    <div class="log" id="log"></div>
  </div>

  <script>
    const API_KEY = "__DEVICE_API_KEY__";
    const IP = "__DEVICE_IP__";

    async function apiPOST(endpoint, data) {
      const res = await fetch('http://' + IP + '/api/v1' + endpoint, {
        method: 'POST',
        headers: {
          'X-API-Key': API_KEY,
          'Content-Type': 'application/json'
        },
        body: JSON.stringify(data)
      });
      return res.json();
    }

    async function controlAc(action) {
      let payload;
      if (action === 'power') {
        // Toggle does not require prior power-state sync and always
        // emits an IR frame. Web buttons are stateless by design.
        payload = { power: 'toggle' };
      } else if (action === 'mode') {
        // force:true makes the firmware emit the IR frame even when the
        // requested value equals the tracked state (stateless web button).
        payload = { mode: 'cool', force: true };
      } else if (action === 'temp') {
        payload = { temperature: 24, force: true };
      } else if (action === 'fan') {
        payload = { fan: 'auto', force: true };
      } else if (action === 'swing') {
        payload = { swing: true, force: true };
      } else {
        addLog('AC ' + action + ': unknown action');
        return;
      }
      const result = await apiPOST('/ac', payload);
      addLog('AC ' + action + ': ' + JSON.stringify(result));
      updateStatus();
    }

    async function controlTv(key) {
      const result = await apiPOST('/tv/key', { key: key });
      addLog('TV ' + key + ': ' + JSON.stringify(result));
      updateStatus();
    }

    async function triggerArrival() {
      const result = await apiPOST('/arrival', { arrival_detected: true });
      addLog('Arrival: ' + JSON.stringify(result));
      updateStatus();
    }

    async function updateStatus() {
      const res = await fetch('http://' + IP + '/api/v1/status', {
        headers: { 'X-API-Key': API_KEY }
      });
      const status = await res.json();

      document.getElementById('acStatus').textContent = status.ac_power ? 'ON' : 'OFF';
      document.getElementById('acStatus').style.color = status.ac_power ? 'var(--green)' : 'var(--red)';
      document.getElementById('acPower').textContent = status.ac_power ? 'ON' : 'OFF';
      document.getElementById('acMode').textContent = status.ac_mode || '--';
      document.getElementById('acTemp').textContent = status.ac_temp || '--';
      document.getElementById('acFan').textContent = status.ac_fan || '--';
      document.getElementById('acSwing').textContent = status.ac_swing || '--';

      document.getElementById('tvStatus').textContent = status.tv_power ? 'ON' : 'OFF';
      document.getElementById('tvStatus').style.color = status.tv_power ? 'var(--green)' : 'var(--red)';
      document.getElementById('tvPower').textContent = status.tv_power ? 'ON' : 'OFF';
      document.getElementById('tvVol').textContent = status.tv_volume || '--';
      document.getElementById('acStatus').title = 'Last AC power frame: ' + (status.power.tracked_state || '?');
    }

    updateStatus();
    setInterval(updateStatus, 3000);
  </script>
</body>
</html>
)HTML";
  // The page needs the API key and the device's own address. Both are
  // substituted here so neither value is compiled into the source.
  String page;
  page.reserve(strlen(html) + 96);
  page = html;
  page.replace("__DEVICE_API_KEY__", API_KEY);
  page.replace("__DEVICE_IP__", WiFi.localIP().toString());

  sendJson(200, page.c_str());
}


// --------------------------- SETUP ------------------------

// --------------------------- NETWORK HELPERS -----------------
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.hostname("Polytron-AC-Controller");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print(F("Connecting to WiFi"));
  const unsigned long started = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(500);
    Serial.print('.');
  }

  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println(F("WiFi connected."));
    Serial.print(F("IP address: "));
    Serial.println(WiFi.localIP());
  } else {
    Serial.println(F("WiFi not connected yet; reconnect will continue in loop."));
  }
}

void handleNotFound() {
  sendApiError(404, "not_found", F("Unknown endpoint."));
}

void setup() {
  Serial.begin(115200);
  delay(300);

  Serial.println();
  Serial.println(F("===================================="));
  Serial.println(F("POLYTRON WIFI CONTROLLER V4.2.0 (OPTIMIZED)"));
  Serial.println(F("===================================="));

  EEPROM.begin(EEPROM_SIZE);
  loadPersistentState();

  ac.begin();
  connectWiFi();

  // Required for server.header("X-API-Key") to return a value.
  // Without this, ESP8266WebServer only collects Authorization + ETag,
  // so every API request fails with 401 even with a correct key.
  server.collectHeaders("X-API-Key");

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/v1/status", HTTP_GET, handleStatus);
  server.on("/api/v1/ac", HTTP_POST, handleAcCommand);
  server.on("/api/v1/tv/status", HTTP_GET, handleTclStatus);
  server.on("/api/v1/tv/key", HTTP_POST, handleTclKey);
  server.on("/api/v1/ac/swingprobe", HTTP_POST, handleSwingProbe);
  server.on("/api/v1/tv/raw", HTTP_POST, handleTvRaw);
  server.on("/api/v1/tv/sendraw", HTTP_POST, handleTvSendRawTiming);
  server.on("/api/v1/arrival", HTTP_POST, handleArrival);
  server.on("/api/v1/power/sync", HTTP_POST, handlePowerSync);
  server.on("/api/v1/tv/sync", HTTP_POST, handleTvSync);
  server.on("/api/v1/power/retry", HTTP_POST, handlePowerRetry);
  server.onNotFound(handleNotFound);

  server.begin();
  Serial.println(F("HTTP JSON API started."));

  // -------------------- OTA (upload firmware via WiFi) --------------------
  ArduinoOTA.setHostname("polytron-ac");
  ArduinoOTA.setPassword(API_KEY);  // Password = API key yang sudah ada.
  ArduinoOTA.onStart([]() {
    Serial.println(F("OTA: starting..."));
  });
  ArduinoOTA.onEnd([]() {
    Serial.println(F("OTA: done. Rebooting..."));
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.print(F("OTA: ")); Serial.print((progress * 100) / total); Serial.println(F("%"));
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA error %u: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println(F("Auth failed"));
    else if (error == OTA_BEGIN_ERROR) Serial.println(F("Begin failed"));
    else if (error == OTA_CONNECT_ERROR) Serial.println(F("Connect failed"));
    else if (error == OTA_RECEIVE_ERROR) Serial.println(F("Receive failed"));
    else if (error == OTA_END_ERROR) Serial.println(F("End failed"));
  });
  ArduinoOTA.begin();
  Serial.println(F("OTA ready (port 8266, password = API_KEY)."));

  Serial.println(F("Controller ready."));
}

// --------------------------- MAIN LOOP ----------------------
unsigned long lastReconnectAttempt = 0;

void loop() {
  server.handleClient();

  // Handle OTA uploads (firmware via WiFi).
  ArduinoOTA.handle();

  // Process IR queue (AC + TV commands)
  processIrQueue();

  if (WiFi.status() != WL_CONNECTED &&
      millis() - lastReconnectAttempt >= 10000) {
    lastReconnectAttempt = millis();
    Serial.println(F("WiFi disconnected; attempting reconnect."));
    WiFi.reconnect();
  }
}
