#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include "secrets.h"

// ---------- Panel geometry ----------
#define PANEL_RES_X  64
#define PANEL_RES_Y  64
#define PANEL_CHAIN  1

// ---------- Trinity pin mapping ----------
#define E_PIN  18

// ---------- MQTT ----------
#define MQTT_BROKER        "192.168.0.171"   // Coolify host LAN IP (from session log)
#define MQTT_PORT          1883
#define TOPIC_INTERRUPT    "marquee/interrupt"
#define DEFAULT_TAKEOVER_S 30                 // fallback when a msg omits "duration"

// ---------- Time / NTP ----------
// America/Winnipeg POSIX TZ string (Central, DST baked in)
static const char* TZ_WINNIPEG = "CST6CDT,M3.2.0,M11.1.0";

// ---------- Takeover text wrapping ----------
#define WRAP_COLS 10    // 64px / 6px-per-char at textSize 1
#define MAX_LINES 8     // 64px / 8px-per-line

MatrixPanel_I2S_DMA* dma_display = nullptr;
uint16_t COL_WHITE, COL_GREEN, COL_RED, COL_BLUE, COL_AMBER;

WiFiClient   net;
PubSubClient mqtt(net);

// ---------- Compositor state (base vs. takeover) ----------
char     pendingText[160]  = "";
uint32_t pendingDurationMs = 0;
bool     takeoverPending   = false;   // a new takeover arrived, render it
bool     takeoverActive    = false;   // a takeover is currently on screen
uint32_t takeoverExpiry    = 0;       // millis() when it pops back to base
bool     baseDirty         = true;    // base needs a full repaint
char     lastClock[6]      = "";

void displaySetup() {
  HUB75_I2S_CFG mxconfig(PANEL_RES_X, PANEL_RES_Y, PANEL_CHAIN);
  mxconfig.gpio.e   = E_PIN;
  mxconfig.clkphase = false;          // proven-good on your panel

  dma_display = new MatrixPanel_I2S_DMA(mxconfig);
  dma_display->begin();
  dma_display->setBrightness8(90);    // cap it — full is blinding on a wall
  dma_display->clearScreen();

  COL_WHITE = dma_display->color565(255, 255, 255);
  COL_GREEN = dma_display->color565(0, 255, 0);
  COL_RED   = dma_display->color565(255, 0, 0);
  COL_BLUE  = dma_display->color565(0, 0, 255);
  COL_AMBER = dma_display->color565(255, 140, 0);
}

void banner(const char* msg, uint16_t colour) {
  dma_display->clearScreen();
  dma_display->setTextSize(1);
  dma_display->setTextColor(colour);
  dma_display->setCursor(2, 2);
  dma_display->print(msg);
}

bool connectWiFi(uint32_t timeout_ms = 20000) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeout_ms)
    delay(250);
  return WiFi.status() == WL_CONNECTED;
}

bool syncTime(uint32_t timeout_ms = 15000) {
  configTzTime(TZ_WINNIPEG, "pool.ntp.org", "time.nist.gov");
  struct tm t;
  uint32_t start = millis();
  while (millis() - start < timeout_ms) {
    if (getLocalTime(&t, 500) && t.tm_year + 1900 > 2020) return true;
    delay(250);
  }
  return false;
}

// ---------- Takeover rendering ----------

// Greedy word-wrap with hard-break for over-long tokens (compact JSON, URLs).
// Fills `lines`, returns the number of lines used (>= 1).
int wrapText(const char* text, char lines[MAX_LINES][WRAP_COLS + 1]) {
  int n   = 0;
  int col = 0;
  lines[0][0] = '\0';

  size_t i = 0, len = strlen(text);
  while (i < len && n < MAX_LINES) {
    while (i < len && text[i] == ' ') i++;          // skip spaces between words
    if (i >= len) break;

    size_t j = i;                                    // measure the word
    while (j < len && text[j] != ' ') j++;
    int wordLen = (int)(j - i);

    while (wordLen > 0 && n < MAX_LINES) {
      int sep   = (col > 0) ? 1 : 0;                 // space before word on a used line
      int avail = WRAP_COLS - col - sep;

      if (avail <= 0) {                              // line full -> next line
        if (++n >= MAX_LINES) break;
        lines[n][0] = '\0'; col = 0;
        continue;
      }
      // whole word fits on a fresh line -> don't split it mid-line
      if (wordLen <= WRAP_COLS && wordLen > avail && col > 0) {
        if (++n >= MAX_LINES) break;
        lines[n][0] = '\0'; col = 0;
        continue;
      }
      int take = (wordLen < avail) ? wordLen : avail;
      if (sep) { strcat(lines[n], " "); col++; }
      strncat(lines[n], text + i, take);
      col     += take;
      i       += take;
      wordLen -= take;
    }
  }
  return (n < MAX_LINES) ? n + 1 : MAX_LINES;
}

void renderTakeover(const char* text) {
  char lines[MAX_LINES][WRAP_COLS + 1];
  int  nLines = wrapText(text, lines);

  dma_display->clearScreen();
  dma_display->setTextSize(1);
  dma_display->setTextColor(COL_AMBER);

  int blockH = nLines * 8;
  int y0 = (PANEL_RES_Y - blockH) / 2;              // vertical center
  if (y0 < 0) y0 = 0;

  for (int i = 0; i < nLines; i++) {
    int w = (int)strlen(lines[i]) * 6;
    int x = (PANEL_RES_X - w) / 2;                  // horizontal center per line
    if (x < 0) x = 0;
    dma_display->setCursor(x, y0 + i * 8);
    dma_display->print(lines[i]);
  }
}

// ---------- MQTT ----------

void onMqtt(char* topic, byte* payload, unsigned int len) {
  if (strcmp(topic, TOPIC_INTERRUPT) != 0) return;   // only takeovers, for now

  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;    // ignore malformed JSON

  // Text lives at "text" (partial) or "render.text" (full takeover).
  const char* text = doc["text"].as<const char*>();
  if (!text) text = doc["render"]["text"].as<const char*>();
  if (!text || !*text) return;                       // nothing to show -> ignore

  uint32_t secs = doc["duration"] | DEFAULT_TAKEOVER_S;   // honor schema, else default

  strncpy(pendingText, text, sizeof(pendingText) - 1);
  pendingText[sizeof(pendingText) - 1] = '\0';
  pendingDurationMs = secs * 1000UL;
  takeoverPending   = true;
}

// Non-blocking, throttled reconnect so the clock keeps ticking if the broker is down.
void mqttEnsure() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) return;
  static uint32_t lastTry = 0;
  if (millis() - lastTry < 3000) return;
  lastTry = millis();

  String cid = "marquee-" + WiFi.macAddress();
  if (mqtt.connect(cid.c_str())) {
    mqtt.subscribe(TOPIC_INTERRUPT);
    Serial.println("[mqtt] connected + subscribed " TOPIC_INTERRUPT);
  } else {
    Serial.printf("[mqtt] connect failed rc=%d\n", mqtt.state());
  }
}

// ---------- Base screen: border + clock ----------
void renderBase() {
  if (baseDirty) {
    dma_display->clearScreen();
    dma_display->drawRect(0, 0, PANEL_RES_X, PANEL_RES_Y, COL_GREEN);  // the border
    lastClock[0] = '\0';                                              // force clock draw
    baseDirty = false;
  }

  struct tm t;
  bool haveTime = getLocalTime(&t, 50) && (t.tm_year + 1900) > 2020;
  char buf[6];
  if (haveTime) strftime(buf, sizeof(buf), "%H:%M", &t);
  else          strcpy(buf, "--:--");               // placeholder until NTP lands

  if (strcmp(buf, lastClock) != 0) {
    strcpy(lastClock, buf);
    dma_display->fillRect(2, 24, 60, 16, 0);        // clear clock area (inside border)
    dma_display->setTextSize(2);
    dma_display->setTextColor(COL_WHITE);
    dma_display->setCursor(2, 24);                  // 5 chars * 12px = 60px, centered
    dma_display->print(buf);
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n[marquee] boot");

  displaySetup();

  banner("WiFi...", COL_BLUE);
  bool wifi = connectWiFi();
  Serial.printf("[marquee] wifi: %s\n",
                wifi ? WiFi.localIP().toString().c_str() : "FAILED");

  if (wifi) {
    banner("NTP...", COL_AMBER);
    bool timeOk = syncTime();
    Serial.printf("[marquee] ntp: %s\n", timeOk ? "ok" : "FAILED");
  }

  mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(512);          // room for JSON takeover payloads

  baseDirty = true;                 // draw the clean base on the first loop
}

void loop() {
  mqttEnsure();
  mqtt.loop();

  uint32_t now = millis();

  // A new takeover arrived -> paint it and start its timer.
  if (takeoverPending) {
    takeoverPending = false;
    renderTakeover(pendingText);
    takeoverActive = true;
    takeoverExpiry = now + pendingDurationMs;
  }

  // Takeover expired -> pop back to base.
  if (takeoverActive && (int32_t)(now - takeoverExpiry) >= 0) {
    takeoverActive = false;
    baseDirty = true;
  }

  // Whoever's on top this frame.
  if (!takeoverActive) renderBase();

  delay(20);
}