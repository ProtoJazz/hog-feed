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
#define TOPIC_LIST         "marquee/list"       // retained: which named list the scroll loops
#define TOPIC_STATUS       "marquee/status"     // retained: what the sign is doing (we publish)
#define STATUS_EVERY_MS    15000                // heartbeat; the UI calls us stale after ~3 misses
#define TOPIC_TZ           "marquee/tz"         // retained: POSIX TZ rule, pushed by the server
#define TOPIC_POOL         "marquee/pool"       // retained: the whole ambient pool, pushed by the server
#define TOPIC_BRIGHTNESS   "marquee/brightness" // retained: {"brightness": 0-255}
#define TOPIC_SCROLL       "marquee/scroll"     // retained: {"speed": 10-200} px/s
#define MQTT_BUFFER        4096                 // a full pool is ~3.9KB max (server enforces)
#define TOPIC_BOTTOM       "marquee/bottom"     // retained: what the bottom zone shows (see onMqtt)
#define FW_VERSION         "0.5.0"
// Last will: the broker publishes this (retained) if we drop without saying goodbye.
static const char* STATUS_OFFLINE = "{\"online\":false}";
#define DEFAULT_TAKEOVER_S 30                 // fallback when a msg omits "duration"

// ---------- Time / NTP ----------
// POSIX TZ rule. The server reads it from tzdata and sends it retained on
// marquee/tz, so rule changes (e.g. Manitoba dropping DST) need no reflash.
// This default (America/Winnipeg: permanent UTC-5) holds until the broker
// replays the retained value, or forever if the broker is unreachable.
char tzRule[48] = "EST5";

// ---------- Frame / scroll tuning ----------
#define FRAME_MS       20    // ~50 fps
#define CHAR_W2        12    // glyph advance at textSize 2 (6px * 2)

// ---------- Zone layout (64px tall panel) ----------
// Top zone:    rows 1..35   -> clock (+ room for more status info soon)
// Divider:     row  36
// Bottom zone: rows 37..62  -> horizontal scroll
// Rule when retuning: pick ZONE_SPLIT_Y first, then each text Y is
// zone_top + (zone_height - 16) / 2 to vertically center 16px (textSize 2) text.
#define CLOCK_Y       10     // textSize 2 clock (16px tall) sits 10..25
#define ZONE_SPLIT_Y  36     // divider line
#define SCROLL_Y      42     // textSize 2 scroll (16px tall) sits 42..57

// ---------- Takeover text wrapping ----------
#define WRAP_COLS 10    // 64px / 6px-per-char at textSize 1
#define MAX_LINES 8     // 64px / 8px-per-line

MatrixPanel_I2S_DMA* dma_display = nullptr;
uint8_t brightness = 90;    // cap it -- full is blinding on a wall
// Scroll speed in px/s (set over MQTT). Sub-pixel progress carries over in
// scrollAcc (thousandths of a px), so any speed works at the fixed frame rate:
// 50 px/s at 20ms frames is exactly the old 1px/frame.
uint16_t scrollSpeed = 50;
uint32_t scrollAcc   = 0;

// ---------- Bottom zone mode (set over MQTT) ----------
// SCROLL: the ambient pool ticker (default). STATIC: centred text the server
// supplies (weather today, plugin output later; `bottomSource` says which).
// NONE: blank. The sign doesn't know what weather is -- it just draws text.
enum BottomMode : uint8_t { BOTTOM_SCROLL, BOTTOM_STATIC, BOTTOM_NONE };
BottomMode bottomMode = BOTTOM_SCROLL;
char bottomText[48]   = "";     // already converted to panel (CP437) bytes
char bottomSource[16] = "";

#define BOTTOM_ZONE_TOP 37      // first row below the divider
#define BOTTOM_ZONE_H   26      // rows 37..62
uint16_t COL_WHITE, COL_GREEN, COL_RED, COL_BLUE, COL_AMBER, COL_DIM;

WiFiClient   net;
PubSubClient mqtt(net);

// ---------- Ambient pool ----------
// The server owns the real pool (Postgres) and sends it retained on marquee/pool:
//   {"v":"1a2b3c4d","lists":{"nsfw":[["Knob",3],["Hog",2]],"sfw":[...]}}
// BUILTIN_POOL is the "floor": the never-goes-dark idle content that scrolls
// until the broker replays the pool, or forever if it never does.
// `list` is which named list the item belongs to. Switching the active list
// swaps the scroll to an entirely different subset (disjoint here: sfw vs nsfw).
#define MAX_POOL  96
#define TEXT_MAX  32     // server enforces the same limit
#define LIST_MAX  15     // matches activeList[16]
struct PoolItem { char text[TEXT_MAX + 1]; uint8_t weight; char list[LIST_MAX + 1]; };

static const PoolItem BUILTIN_POOL[] = {
  { "Knob",      3, "nsfw" },
  { "Hog",       2, "nsfw" },
  { "Rod",       2, "nsfw" },
  { "Segfault",  3, "sfw"  },
  { "Null",      2, "sfw"  },
  { "Deadlock",  2, "sfw"  },
  { "Javsscript",      1, "sfw"  },
  { "Yak-shave", 1, "sfw"  },
  { "Refactor",  2, "sfw"  },
  { "React", 1, "sfw"  },   // wider than the panel: exercises off-screen scroll clipping
};
constexpr int BUILTIN_N = sizeof(BUILTIN_POOL) / sizeof(BUILTIN_POOL[0]);

PoolItem pool[MAX_POOL];
int      poolN = 0;
char     poolVer[12] = "builtin";   // server's content hash, echoed in status as pool_v

// Incoming pools are parsed fully into here, then copied over `pool`, so a
// malformed message can never leave a half-written pool behind.
PoolItem incomingPool[MAX_POOL];

void loadBuiltinPool() {
  memcpy(pool, BUILTIN_POOL, sizeof(BUILTIN_POOL));
  poolN = BUILTIN_N;
}

// ---------- Active list (standing config, restored from retained MQTT) ----------
// The scroll loops only items whose `list` matches this. Persisted by the
// broker's retained marquee/list message: on boot the ESP32 subscribes and the
// broker immediately replays the last setting. If the broker is down, this
// compile-time default holds until it returns (the floor absorbs it) -- "nsfw"
// keeps the plan's slang floor as the worst-case idle content.
char activeList[16] = "nsfw";

// ---------- Base-owned scroll state ----------
// OWNERSHIP RULE: only the base render path touches these. The takeover path
// must NEVER write scrollX / currentItem. That single discipline is what makes
// "scroll survives a takeover" free: base skips rendering while a takeover is up,
// so the scroll simply freezes and resumes from the exact same offset on pop.
int currentItem = 0;
int scrollX     = PANEL_RES_X;   // start off the right edge
// The text actually scrolling. Copied at pick time so a pool swap mid-scroll
// can't change (or free) what's on screen; the new pool applies at the next pick.
char currentText[TEXT_MAX + 1] = "";

// ---------- Compositor state (base vs. takeover) ----------
char     pendingText[160]  = "";
uint32_t pendingDurationMs = 0;
bool     takeoverPending   = false;   // a new takeover arrived, latch it
bool     takeoverActive    = false;   // a takeover is currently on screen
uint32_t takeoverExpiry    = 0;       // millis() when it pops back to base

// ---------- Status reporting ----------
// Set from anywhere (incl. the MQTT callback) to publish on the next loop pass.
// Publishing from inside onMqtt would re-enter PubSubClient, so we defer.
bool     statusDirty  = true;
uint32_t lastStatusMs = 0;

void displaySetup() {
  HUB75_I2S_CFG mxconfig(PANEL_RES_X, PANEL_RES_Y, PANEL_CHAIN);
  mxconfig.gpio.e     = E_PIN;
  mxconfig.clkphase   = false;        // proven-good on your panel
  mxconfig.double_buff = true;        // draw to back buffer, flip each frame

  dma_display = new MatrixPanel_I2S_DMA(mxconfig);
  dma_display->begin();
  dma_display->setBrightness8(brightness);
  dma_display->setTextWrap(false);    // horizontal ticker: clip off-screen glyphs, don't wrap them
  dma_display->cp437(true);           // correct glyph indexes above 0x7F (e.g. 0xF8 = degree sign)
  dma_display->clearScreen();

  COL_WHITE = dma_display->color565(255, 255, 255);
  COL_GREEN = dma_display->color565(0, 255, 0);
  COL_RED   = dma_display->color565(255, 0, 0);
  COL_BLUE  = dma_display->color565(0, 0, 255);
  COL_AMBER = dma_display->color565(255, 140, 0);
  COL_DIM   = dma_display->color565(0, 60, 0);      // dim green divider
}

// Boot banners: draw + flip so they're visible during the blocking WiFi/NTP waits.
void banner(const char* msg, uint16_t colour) {
  dma_display->clearScreen();
  dma_display->setTextSize(1);
  dma_display->setTextColor(colour);
  dma_display->setCursor(2, 2);
  dma_display->print(msg);
  dma_display->flipDMABuffer();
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
  configTzTime(tzRule, "pool.ntp.org", "time.nist.gov");
  struct tm t;
  uint32_t start = millis();
  while (millis() - start < timeout_ms) {
    if (getLocalTime(&t, 500) && t.tm_year + 1900 > 2020) return true;
    delay(250);
  }
  return false;
}

// ---------- Weighted selection ----------

// Is this item in the currently-active list?
bool itemInList(int i) {
  return strcmp(pool[i].list, activeList) == 0;
}

// How many items are selectable right now. If the active list matches nothing
// (e.g. a list name with no members yet), the whole pool is selectable via
// pickWeighted's fallback -- so report poolN in that case, not 0.
int selectableCount() {
  int n = 0;
  for (int i = 0; i < poolN; i++) if (itemInList(i)) n++;
  return (n == 0) ? poolN : n;
}

int pickWeighted() {
  // Sum weights over the active list. If it's empty, fall back to the full pool
  // -- the guiding principle: the floor never goes dark.
  bool ignoreList = false;
  uint32_t total = 0;
  for (int i = 0; i < poolN; i++)
    if (itemInList(i)) total += pool[i].weight;
  if (total == 0) {
    ignoreList = true;
    for (int i = 0; i < poolN; i++) total += pool[i].weight;
  }

  uint32_t r = esp_random() % total;
  for (int i = 0; i < poolN; i++) {
    if (!ignoreList && !itemInList(i)) continue;
    if (r < pool[i].weight) return i;
    r -= pool[i].weight;
  }
  return 0;
}

// Weighted pick, avoiding an immediate repeat when there's room to.
int pickNext(int prev) {
  if (selectableCount() <= 1) return pickWeighted();  // no room to avoid a repeat
  int idx;
  do { idx = pickWeighted(); } while (idx == prev);
  return idx;
}

// Pick the next item and latch its text for the scroll.
void advanceItem() {
  currentItem = pickNext(currentItem);
  strncpy(currentText, pool[currentItem].text, TEXT_MAX);
  currentText[TEXT_MAX] = '\0';
}

// ---------- Base render: clock (top) + scroll (bottom), full redraw ----------
// UTF-8 -> panel bytes for the built-in GFX font: ASCII passes through,
// "°" becomes CP437 0xF8, anything else non-ASCII becomes '?'.
void utf8ToPanel(const char* in, char* out, size_t outSize) {
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < outSize; ) {
    uint8_t c = (uint8_t)in[i];
    if (c < 0x80)                                        { out[o++] = (char)c; i += 1; }
    else if (c == 0xC2 && (uint8_t)in[i + 1] == 0xB0)    { out[o++] = (char)0xF8; i += 2; }
    else {
      out[o++] = '?';
      i++;
      while (((uint8_t)in[i] & 0xC0) == 0x80) i++;       // skip continuation bytes
    }
  }
  out[o] = '\0';
}

// Centred static text in the bottom zone: textSize 2 if it fits, else 1 (clipped).
void renderBottomStatic() {
  int len  = (int)strlen(bottomText);
  int size = (len * CHAR_W2 <= PANEL_RES_X - 2) ? 2 : 1;
  int w    = len * 6 * size;
  int h    = 8 * size;
  int x    = (PANEL_RES_X - w) / 2;
  if (x < 1) x = 1;
  dma_display->setTextSize(size);
  dma_display->setTextColor(COL_AMBER);
  dma_display->setCursor(x, BOTTOM_ZONE_TOP + (BOTTOM_ZONE_H - h) / 2);
  dma_display->print(bottomText);
}

void renderBottomScroll() {
  const char* text = currentText;
  dma_display->setTextSize(2);
  dma_display->setTextColor(COL_AMBER);
  dma_display->setCursor(scrollX, SCROLL_Y);        // GFX clips off-screen glyphs
  dma_display->print(text);

  scrollAcc += (uint32_t)scrollSpeed * FRAME_MS;   // px/s * ms = thousandths of a px
  scrollX   -= scrollAcc / 1000;
  scrollAcc %= 1000;
  int textW = (int)strlen(text) * CHAR_W2;
  if (scrollX <= -textW) {                          // fully exited the left edge
    advanceItem();
    scrollX = PANEL_RES_X;
  }
}

void renderBase() {
  dma_display->clearScreen();

  // --- bottom zone ---
  switch (bottomMode) {
    case BOTTOM_SCROLL: renderBottomScroll(); break;   // only this advances the scroll
    case BOTTOM_STATIC: renderBottomStatic(); break;
    case BOTTOM_NONE:   break;
  }

  // --- top zone: clock ---
  struct tm t;
  bool haveTime = getLocalTime(&t, 5) && (t.tm_year + 1900) > 2020;  // returns instantly once synced
  char buf[6];
  if (haveTime) strftime(buf, sizeof(buf), "%H:%M", &t);
  else          strcpy(buf, "--:--");
  dma_display->setTextSize(2);
  dma_display->setTextColor(COL_WHITE);
  dma_display->setCursor(2, CLOCK_Y);               // 5 chars * 12px = 60px, centered
  dma_display->print(buf);

  // --- frame on top: border + zone divider (text slides behind it) ---
  dma_display->drawRect(0, 0, PANEL_RES_X, PANEL_RES_Y, COL_GREEN);
  dma_display->drawFastHLine(0, ZONE_SPLIT_Y, PANEL_RES_X, COL_DIM);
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

// Full redraw every frame while active (required for double buffering: both
// buffers must converge to the takeover image or they'd flicker vs. stale base).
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
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;    // ignore malformed JSON

  // --- list: standing config, arrives retained on (re)subscribe ---
  if (strcmp(topic, TOPIC_LIST) == 0) {
    const char* list = doc["list"].as<const char*>();
    if (!list || !*list) return;
    strncpy(activeList, list, sizeof(activeList) - 1);
    activeList[sizeof(activeList) - 1] = '\0';
    Serial.printf("[list] active=%s\n", activeList);
    statusDirty = true;
    return;                                           // takes effect at the next item boundary
  }

  // --- pool: the whole ambient pool, arrives retained on (re)subscribe ---
  if (strcmp(topic, TOPIC_POOL) == 0) {
    JsonObject lists = doc["lists"].as<JsonObject>();
    if (lists.isNull()) return;

    int n = 0;
    for (JsonPair kv : lists) {
      const char* name = kv.key().c_str();
      size_t nameLen = strlen(name);
      if (nameLen == 0 || nameLen > LIST_MAX) continue;

      for (JsonVariant entry : kv.value().as<JsonArray>()) {
        if (n >= MAX_POOL) break;
        const char* text = entry[0].as<const char*>();
        int weight = entry[1] | 1;
        if (!text || !*text || strlen(text) > TEXT_MAX) continue;
        if (weight < 1)   weight = 1;
        if (weight > 255) weight = 255;

        strcpy(incomingPool[n].text, text);
        strcpy(incomingPool[n].list, name);
        incomingPool[n].weight = (uint8_t)weight;
        n++;
      }
    }

    // Never go dark: an empty pool would leave nothing to pick (and divide by zero).
    if (n == 0) {
      Serial.println("[pool] empty pool ignored, keeping current");
      return;
    }

    memcpy(pool, incomingPool, n * sizeof(PoolItem));
    poolN = n;
    if (currentItem >= poolN) currentItem = 0;   // currentText keeps scrolling untouched

    const char* v = doc["v"] | "?";
    strncpy(poolVer, v, sizeof(poolVer) - 1);
    poolVer[sizeof(poolVer) - 1] = '\0';
    Serial.printf("[pool] %d items, v=%s\n", poolN, poolVer);
    statusDirty = true;
    return;
  }

  // --- brightness: retained, applies immediately ---
  if (strcmp(topic, TOPIC_BRIGHTNESS) == 0) {
    if (!doc["brightness"].is<int>()) return;
    int b = doc["brightness"].as<int>();
    if (b < 0 || b > 255) return;
    brightness = (uint8_t)b;
    dma_display->setBrightness8(brightness);
    Serial.printf("[brightness] %d\n", brightness);
    statusDirty = true;
    return;
  }

  // --- bottom: zone mode, retained ---
  //   {"mode":"scroll"} | {"mode":"none"} |
  //   {"mode":"static","text":"-12°C","source":"weather"}
  // Unknown modes and empty static text are ignored, keeping the current mode.
  if (strcmp(topic, TOPIC_BOTTOM) == 0) {
    const char* mode = doc["mode"] | "";
    if (strcmp(mode, "scroll") == 0) {
      if (bottomMode != BOTTOM_SCROLL) {
        advanceItem();                       // fresh item from the right edge
        scrollX   = PANEL_RES_X;
        scrollAcc = 0;
      }
      bottomMode = BOTTOM_SCROLL;
    } else if (strcmp(mode, "none") == 0) {
      bottomMode = BOTTOM_NONE;
    } else if (strcmp(mode, "static") == 0) {
      const char* text = doc["text"] | "";
      if (!*text) return;
      utf8ToPanel(text, bottomText, sizeof(bottomText));
      bottomMode = BOTTOM_STATIC;
    } else {
      return;
    }
    strncpy(bottomSource, doc["source"] | "", sizeof(bottomSource) - 1);
    bottomSource[sizeof(bottomSource) - 1] = '\0';
    Serial.printf("[bottom] %s %s\n", mode, bottomSource);
    statusDirty = true;
    return;
  }

  // --- scroll: speed in px/s, retained, applies from the next frame ---
  if (strcmp(topic, TOPIC_SCROLL) == 0) {
    if (!doc["speed"].is<int>()) return;
    int v = doc["speed"].as<int>();
    if (v < 10 || v > 200) return;
    scrollSpeed = (uint16_t)v;
    Serial.printf("[scroll] %d px/s\n", scrollSpeed);
    statusDirty = true;
    return;
  }

  // --- tz: clock rule, arrives retained on (re)subscribe ---
  if (strcmp(topic, TOPIC_TZ) == 0) {
    const char* tz = doc["tz"].as<const char*>();
    if (!tz || !*tz || strlen(tz) >= sizeof(tzRule)) return;   // keep the current rule
    if (strcmp(tz, tzRule) == 0) return;                        // unchanged (normal on reconnect)
    strncpy(tzRule, tz, sizeof(tzRule) - 1);
    tzRule[sizeof(tzRule) - 1] = '\0';
    setenv("TZ", tzRule, 1);   // applies immediately; NTP keeps running in UTC underneath
    tzset();
    Serial.printf("[tz] rule=%s\n", tzRule);
    statusDirty = true;
    return;
  }

  // --- interrupt: a takeover ---
  if (strcmp(topic, TOPIC_INTERRUPT) == 0) {
    // Text lives at "text" (partial) or "render.text" (full takeover).
    const char* text = doc["text"].as<const char*>();
    if (!text) text = doc["render"]["text"].as<const char*>();
    if (!text || !*text) return;                       // nothing to show -> ignore

    uint32_t secs = doc["duration"] | DEFAULT_TAKEOVER_S;   // honor schema, else default

    strncpy(pendingText, text, sizeof(pendingText) - 1);
    pendingText[sizeof(pendingText) - 1] = '\0';
    pendingDurationMs = secs * 1000UL;
    takeoverPending   = true;
    return;
  }
}

// One retained JSON snapshot on marquee/status. ~200 bytes, inside the 512 buffer.
void publishStatus() {
  JsonDocument doc;
  doc["online"]     = true;
  doc["fw"]         = FW_VERSION;
  doc["id"]         = "marquee-" + WiFi.macAddress();
  doc["ip"]         = WiFi.localIP().toString();
  doc["rssi"]       = WiFi.RSSI();
  doc["uptime"]     = millis() / 1000;
  doc["ntp"]        = time(nullptr) > 1600000000;   // epoch sanity check, same as the clock's
  doc["tz"]         = tzRule;
  doc["brightness"] = brightness;
  doc["scroll"]     = scrollSpeed;
  doc["bottom"]     = bottomMode == BOTTOM_SCROLL ? "scroll"
                    : bottomMode == BOTTOM_STATIC ? "static" : "none";
  if (*bottomSource) doc["bottom_src"] = bottomSource;
  doc["list"]       = activeList;
  doc["item"]       = currentText;
  doc["pool_v"]     = poolVer;
  doc["pool_n"]     = poolN;

  if (takeoverActive) {
    JsonObject t = doc["takeover"].to<JsonObject>();
    t["text"]      = pendingText;
    int32_t left   = (int32_t)(takeoverExpiry - millis());
    t["remaining"] = left > 0 ? (left + 999) / 1000 : 0;
  } else {
    doc["takeover"] = nullptr;
  }

  char buf[768];   // ~260 bytes + up to 159 of takeover text
  size_t n = serializeJson(doc, buf, sizeof(buf));
  if (n == 0 || n >= sizeof(buf)) {
    Serial.println("[status] payload too big, skipped");
    return;
  }
  mqtt.publish(TOPIC_STATUS, (const uint8_t*)buf, n, true);
  lastStatusMs = millis();
  statusDirty  = false;
}

// Non-blocking, throttled reconnect so the floor keeps scrolling if the broker is down.
void mqttEnsure() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) return;
  static uint32_t lastTry = 0;
  if (millis() - lastTry < 3000) return;
  lastTry = millis();

  String cid = "marquee-" + WiFi.macAddress();
  // Last will: if we vanish (power cut, crash, Wi-Fi drop) the broker marks us offline.
  if (mqtt.connect(cid.c_str(), TOPIC_STATUS, 0, true, STATUS_OFFLINE)) {
    mqtt.subscribe(TOPIC_INTERRUPT);
    mqtt.subscribe(TOPIC_LIST);       // retained value replays immediately
    mqtt.subscribe(TOPIC_TZ);         // same: server-pushed clock rule
    mqtt.subscribe(TOPIC_POOL);       // same: server-owned ambient pool
    mqtt.subscribe(TOPIC_BRIGHTNESS); // same: panel brightness
    mqtt.subscribe(TOPIC_SCROLL);     // same: scroll speed
    mqtt.subscribe(TOPIC_BOTTOM);     // same: bottom zone mode
    statusDirty = true;               // overwrite the retained "offline" right away
    Serial.println("[mqtt] connected + subscribed interrupt/list/tz/pool/brightness/scroll/bottom");
  } else {
    Serial.printf("[mqtt] connect failed rc=%d\n", mqtt.state());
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
  mqtt.setBufferSize(MQTT_BUFFER);  // room for a full pool payload

  loadBuiltinPool();                // the floor, until the broker replays the real pool
  currentItem = -1;
  advanceItem();                    // seed the scroll
  scrollX     = PANEL_RES_X;
}

void loop() {
  mqttEnsure();
  mqtt.loop();

  uint32_t now = millis();

  // A new takeover arrived -> latch it and start its timer.
  if (takeoverPending) {
    takeoverPending = false;
    takeoverActive  = true;
    takeoverExpiry  = now + pendingDurationMs;
    statusDirty     = true;
  }

  // Takeover expired -> pop back to base (scroll resumes from its frozen offset).
  if (takeoverActive && (int32_t)(now - takeoverExpiry) >= 0) {
    takeoverActive = false;
    statusDirty    = true;
  }

  // Report on change, plus a heartbeat so the UI can tell we're still alive.
  if (mqtt.connected() && (statusDirty || now - lastStatusMs >= STATUS_EVERY_MS)) {
    publishStatus();
  }

  // Draw whoever's on top this frame to the back buffer, then flip.
  if (takeoverActive) renderTakeover(pendingText);   // does NOT touch scroll state
  else                renderBase();                  // advances + draws the scroll

  dma_display->flipDMABuffer();
  delay(FRAME_MS);
}