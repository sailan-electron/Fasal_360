/*
 * Fasal 360 - ESP32 Farm Controller (ON/OFF version)
 * ------------------------------------------------------------
 *  GPIO26 : Field lights ON/OFF  (relay IN)   (GPIO2 on-board LED mirrors it)
 *  GPIO25 : Shed lights  ON/OFF  (relay IN)
 *  GPIO27 : Pump         ON/OFF  (relay IN)
 *  GPIO34 : Rain sensor input (AO analog; input-only pin, powered from 3.3V)
 *  Nothing else is driven.
 *
 *  Link : WiFi REST API -> used by the Fasal 360 dashboard (3D farm)
 *  Works with Arduino-ESP32 core 2.x AND 3.x   |   Board: "ESP32 Dev Module"
 *
 *  API (JSON, CORS enabled):
 *    GET /api/status             -> {"rain":0|1,"bulb":0|1,"shed":0|1,"pump":0|1,"speed":100,...}
 *    GET /api/bulb?state=1|0     -> field lights
 *    GET /api/shed?state=1|0     -> shed lights
 *    GET /api/pump?state=1|0     -> pump (any &speed= is accepted and ignored)
 *    GET /api/all?state=0|1      -> everything ON / OFF
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>

// ===================== USER SETTINGS =====================
const char* WIFI_SSID     = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// ESP32's own hotspot (dashboard IP = 192.168.4.1)
const char* AP_SSID       = "Fasal360-Farm";
const char* AP_PASSWORD   = "fasal1234";        // min 8 chars

// TRUE = always create the ESP32's own WiFi (most reliable)
const bool FORCE_AP_MODE  = true;

// Relay boards are usually ACTIVE-LOW (IN pin LOW = relay ON)
const bool RELAY_ACTIVE_LOW = false;   // false = pin goes HIGH (3.3 V) when ON. Set true only for active-LOW relay modules

// For 5V active-low relay modules driven from 3.3V: OFF = release the pin (high-impedance)
const bool RELAY_OPEN_DRAIN = false;   // false = pin is always driven (HIGH or LOW). true = OFF releases the pin (never HIGH)

// Per-channel inversion (true = relay does the OPPOSITE of the dashboard switch)
const bool INVERT_LIGHT = true;    // main/field light GPIO26: dashboard OFF -> light ON, dashboard ON -> light OFF
const bool INVERT_SHED  = false;   // shed lights GPIO25
const bool INVERT_PUMP  = false;   // pump GPIO27

// Rain sensor (YL-83 / FC-37 style module). Wet = LOW analog value.
const bool     RAIN_USE_ANALOG   = true;   // true = use AO pin; false = use DO pin (LOW = rain)
const int      RAIN_WET_BELOW    = 2500;   // analog 0-4095: below this = wet
const int      RAIN_DRY_ABOVE    = 3000;   // above this = dry again (hysteresis)
const uint32_t RAIN_CONFIRM_MS   = 3000;   // reading must hold this long before state changes

// Safety: pump auto-stops after this many minutes (0 = disabled)
const uint32_t PUMP_MAX_RUN_MIN = 30;
// =========================================================

#define PIN_LIGHT  26
#define PIN_PUMP   27
#define PIN_SHED   25   // shed lights relay
#define PIN_RAIN   34   // rain sensor (AO or DO), input only
#define PIN_LED     2   // on-board LED = follows the light

WebServer server(80);

bool     bulbOn = false;
bool     pumpOn = false;
bool     shedOn = false;
bool     rainOn = false;
int      rainRaw = 4095;
uint32_t pumpStartedAt = 0;
bool     apMode = false;

// ---------------------- Outputs -------------------------
void driveRelay(uint8_t pin, bool on, bool invert) {
  if (invert) on = !on;
  if (RELAY_ACTIVE_LOW && RELAY_OPEN_DRAIN) {
    if (on) { pinMode(pin, OUTPUT); digitalWrite(pin, LOW); }
    else    { pinMode(pin, INPUT); }                    // released; module pulls it up
  } else {
    bool level = RELAY_ACTIVE_LOW ? !on : on;
    pinMode(pin, OUTPUT);
    digitalWrite(pin, level ? HIGH : LOW);
  }
}

void setBulb(bool on) { bulbOn = on; driveRelay(PIN_LIGHT, on, INVERT_LIGHT); digitalWrite(PIN_LED, on ? HIGH : LOW); Serial.printf("[LIGHT] %s\n", on ? "ON" : "OFF"); }
void setShed(bool on) { shedOn = on; driveRelay(PIN_SHED, on, INVERT_SHED); Serial.printf("[SHED] %s\n", on ? "ON" : "OFF"); }
void setPump(bool on) {
  if (on && !pumpOn) pumpStartedAt = millis();
  pumpOn = on; driveRelay(PIN_PUMP, on, INVERT_PUMP);
  Serial.printf("[PUMP] %s\n", on ? "ON" : "OFF");
}

// ---------------------- HTTP helpers --------------------
void addCors() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Allow-Private-Network", "true");
  server.sendHeader("Cache-Control", "no-store");
}

String statusJson() {
  String s = "{";
  s += "\"rain\":"  + String(rainOn ? 1 : 0) + ",";
  s += "\"rainRaw\":" + String(rainRaw) + ",";
  s += "\"bulb\":"  + String(bulbOn ? 1 : 0) + ",";
  s += "\"pump\":"  + String(pumpOn ? 1 : 0) + ",";
  s += "\"shed\":"  + String(shedOn ? 1 : 0) + ",";
  s += "\"speed\":100,";                                  // kept so the dashboard stays happy
  s += "\"mode\":\"" + String(apMode ? "AP" : "STA") + "\",";
  s += "\"ip\":\""   + (apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString()) + "\",";
  s += "\"rssi\":"   + String(apMode ? 0 : WiFi.RSSI()) + ",";
  s += "\"uptime\":" + String(millis() / 1000);
  s += "}";
  return s;
}

void sendStatus() { addCors(); server.send(200, "application/json", statusJson()); }
void handleOptions() { addCors(); server.send(204); }

bool parseState(bool &out) {
  if (!server.hasArg("state")) return false;
  String v = server.arg("state"); v.toLowerCase();
  out = (v == "1" || v == "on" || v == "true");
  return true;
}

void updateRain() {
  static uint32_t lastRead = 0, since = 0;
  static bool pending = false;
  if (millis() - lastRead < 200) return;
  lastRead = millis();
  bool wet;
  if (RAIN_USE_ANALOG) {
    long sum = 0; for (int i = 0; i < 8; i++) sum += analogRead(PIN_RAIN);
    rainRaw = sum / 8;
    wet = rainOn ? (rainRaw < RAIN_DRY_ABOVE) : (rainRaw < RAIN_WET_BELOW);
  } else {
    wet = (digitalRead(PIN_RAIN) == LOW);
    rainRaw = wet ? 0 : 4095;
  }
  if (wet == rainOn) { pending = false; return; }
  if (!pending) { pending = true; since = millis(); return; }
  if (millis() - since >= RAIN_CONFIRM_MS) {
    rainOn = wet; pending = false;
    Serial.printf("[RAIN] %s (raw %d)\n", rainOn ? "DETECTED" : "stopped", rainRaw);
  }
}

void handleBulb() {
  if (server.method() == HTTP_OPTIONS) { handleOptions(); return; }
  bool st;
  if (!parseState(st)) { addCors(); server.send(400, "application/json", "{\"error\":\"state=1|0 required\"}"); return; }
  setBulb(st); sendStatus();
}

void handleShed() {
  if (server.method() == HTTP_OPTIONS) { handleOptions(); return; }
  bool st;
  if (!parseState(st)) { addCors(); server.send(400, "application/json", "{\"error\":\"state=1|0 required\"}"); return; }
  setShed(st); sendStatus();
}

void handlePump() {
  if (server.method() == HTTP_OPTIONS) { handleOptions(); return; }
  bool st;
  if (!parseState(st)) { addCors(); server.send(400, "application/json", "{\"error\":\"state=1|0 required\"}"); return; }
  setPump(st); sendStatus();
}

void handleAll() {
  if (server.method() == HTTP_OPTIONS) { handleOptions(); return; }
  bool st = false; parseState(st);
  setBulb(st); setShed(st); setPump(st); sendStatus();
}

void handleNotFound() {
  if (server.method() == HTTP_OPTIONS) { handleOptions(); return; }
  addCors(); server.send(404, "application/json", "{\"error\":\"not found\"}");
}

void handleRoot() {
  addCors();
  server.send(200, "text/html",
    "<h2>Fasal 360 ESP32 online</h2><p>Open the Fasal 360 dashboard and enter this device's IP.</p>"
    "<p><a href='/api/status'>/api/status</a></p>");
}

// ---------------------- WiFi ----------------------------
void startWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  if (!FORCE_AP_MODE) WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t t0 = millis();
  while (!FORCE_AP_MODE && WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(300); Serial.print('.'); }
  if (WiFi.status() == WL_CONNECTED) {
    apMode = false;
    Serial.printf("\nConnected. IP = %s\n", WiFi.localIP().toString().c_str());
  } else {
    apMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    Serial.printf("\nHotspot '%s'  IP = %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  }
  if (MDNS.begin("fasalfarm")) Serial.println("mDNS: http://fasalfarm.local");
}

// ---------------------- Arduino -------------------------
void setup() {
  Serial.begin(115200);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_RAIN, INPUT);
  analogReadResolution(12);
  setBulb(false);          // safe OFF at boot
  setShed(false);
  setPump(false);
  startWiFi();

  server.on("/",           HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_ANY, []() { if (server.method() == HTTP_OPTIONS) handleOptions(); else sendStatus(); });
  server.on("/api/bulb",   HTTP_ANY, handleBulb);
  server.on("/api/shed",   HTTP_ANY, handleShed);
  server.on("/api/pump",   HTTP_ANY, handlePump);
  server.on("/api/all",    HTTP_ANY, handleAll);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("HTTP server started");
}

void loop() {
  server.handleClient();
  updateRain();

  if (pumpOn && PUMP_MAX_RUN_MIN > 0 && millis() - pumpStartedAt > PUMP_MAX_RUN_MIN * 60000UL) {
    Serial.println("[SAFETY] Pump max run time reached – stopping");
    setPump(false);
  }

  static uint32_t lastCheck = 0;
  if (!apMode && millis() - lastCheck > 10000) {
    lastCheck = millis();
    if (WiFi.status() != WL_CONNECTED) { Serial.println("WiFi lost – reconnecting"); WiFi.reconnect(); }
  }
}
