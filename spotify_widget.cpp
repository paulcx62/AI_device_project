// ============================================================
//  spotify_widget.cpp
// ============================================================
//  Now-playing view: 320x320 album art with overlaid text.
//
//  Network I/O runs on its own FreeRTOS task. A 320x320 RGB565
//  fetch is 204800 bytes and takes 1-3s; doing that inline would
//  stall the WebSocket read and chop audio mid-conversation.
//  The task never touches the display - it fills a PSRAM buffer
//  and raises a flag, and spotifyTick() paints from the main loop.
//
//  Handheld only. The Core2 panel is 320x240 and cannot show a
//  320x320 image, so the whole body is guarded and the other
//  boards get no-op stubs.
// ============================================================

#include "spotify_widget.h"

#ifdef BOARD_WAVESHARE_S3

#include "board.h"
#include "provisioning.h"     // provisionToken()
#include "json_scan.h"        // jsonFindString()
#include "secrets.h"          // RELAY_HOST / RELAY_PORT

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

// ---- layout -------------------------------------------------
//  y < 56 belongs to the title and back chevron drawn by main.cpp,
//  same as the Weather and Clock views.
static const int ART_X     = 0;
static const int ART_Y     = 56;
static const int ART_W     = 320;
static const int ART_H     = 320;

static const int SCRIM_H   = 118;    // darkened band at the foot of the art
static const int TEXT_LEFT = 14;

static const size_t ART_BYTES = (size_t)ART_W * ART_H * 2;   // 204800

//  If reds and blues come out transposed, flip this. Which way round
//  it needs to be depends on the panel config in board_waveshare.cpp,
//  not on anything the relay sends.
static const bool ART_SWAP_BYTES = true;

// ---- poll interval ------------------------------------------
const uint32_t SPOTIFY_POLL_STEPS[] = { 10000, 15000, 30000, 60000 };
const uint8_t  SPOTIFY_POLL_STEP_COUNT =
    sizeof(SPOTIFY_POLL_STEPS) / sizeof(SPOTIFY_POLL_STEPS[0]);

static uint32_t pollIntervalMs = 15000;

// ---- state --------------------------------------------------
struct NowPlaying {
  char     trackId[40] = {0};
  char     title[96]   = {0};
  char     artist[96]  = {0};
  char     album[96]   = {0};
  bool     isPlaying   = false;
  uint32_t progressMs  = 0;
  uint32_t durationMs  = 0;
  bool     valid       = false;    // false == relay sent nowPlaying:null
};

static SemaphoreHandle_t stateMux = nullptr;
static NowPlaying np;
static char drawnTrackId[40] = {0};
static bool drawnIsPlaying   = false;   // play state the screen currently shows
static char artTrackId[40]   = {0};

static uint16_t* artBuf = nullptr;
static volatile bool artValid  = false;
static volatile bool metaDirty = false;
static volatile bool artDirty  = false;
static volatile bool fetchBusy = false;

static bool     viewActive   = false;
static uint32_t lastPollMs   = 0;
static bool     forceRepaint = true;
static bool     artScrimmed  = false;

static TaskHandle_t fetchTaskHandle = nullptr;
static Preferences  spotifyPrefs;

static void lockState()   { xSemaphoreTake(stateMux, portMAX_DELAY); }
static void unlockState() { xSemaphoreGive(stateMux); }

// ---- JSON ---------------------------------------------------
//  json_scan.h only returns quoted values - the relay formats the
//  weather payload as flat strings precisely so that is enough.
//  /api/music/now is a stock JSON shape with real numbers, booleans
//  and a nested object, so numbers and bools are scanned here rather
//  than pulling ArduinoJson into the build.
//
//  This is a flat key search, not a parser. It is safe for this payload
//  because every key in it is unique, including inside nowPlaying.
static bool jsonFindRaw(const char* p, size_t len, const char* key,
                        const char** out, size_t* outLen) {
  char pat[40];
  int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
  if (pn <= 0 || (size_t)pn >= sizeof(pat)) return false;

  for (size_t i = 0; i + (size_t)pn < len; ++i) {
    if (memcmp(p + i, pat, (size_t)pn) != 0) continue;
    size_t j = i + (size_t)pn;
    while (j < len && (p[j] == ' ' || p[j] == '\t')) j++;
    if (j >= len || p[j] != ':') continue;
    j++;
    while (j < len && (p[j] == ' ' || p[j] == '\t')) j++;
    size_t s = j;
    while (j < len && p[j] != ',' && p[j] != '}' && p[j] != ']') j++;
    size_t e = j;
    while (e > s && (p[e - 1] == ' ' || p[e - 1] == '\t')) e--;
    if (e == s) return false;
    *out = p + s;
    *outLen = e - s;
    return true;
  }
  return false;
}

static uint32_t jsonFindU32(const char* p, size_t len,
                            const char* key, uint32_t fallback) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindRaw(p, len, key, &v, &n)) return fallback;
  char buf[20];
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, v, n); buf[n] = '\0';
  return (uint32_t)strtoul(buf, nullptr, 10);
}

static bool jsonFindBool(const char* p, size_t len,
                         const char* key, bool fallback) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindRaw(p, len, key, &v, &n)) return fallback;
  return (n >= 4 && memcmp(v, "true", 4) == 0);
}

//  Missing counts as null: if nowPlaying is absent there is nothing
//  to show either way.
static bool jsonKeyIsNull(const char* p, size_t len, const char* key) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindRaw(p, len, key, &v, &n)) return true;
  return (n >= 4 && memcmp(v, "null", 4) == 0);
}

static void copyField(const char* p, size_t len, const char* key,
                      char* dst, size_t dstSize) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindString(p, len, key, &v, &n)) { dst[0] = '\0'; return; }
  if (n >= dstSize) n = dstSize - 1;
  memcpy(dst, v, n);
  dst[n] = '\0';
}

// ---- scrim --------------------------------------------------
//  Darken the bottom rows in the buffer once per fetch. Cheaper than
//  blending at draw time, and artScrimmed stops a repaint darkening
//  the same pixels twice.
static void applyScrim() {
  if (!artBuf || artScrimmed) return;
  for (int row = 0; row < SCRIM_H; ++row) {
    int y = ART_H - SCRIM_H + row;
    uint16_t shade = (uint16_t)((row * 210) / SCRIM_H);
    uint16_t keep  = 256 - shade;
    uint16_t* line = artBuf + (size_t)y * ART_W;
    for (int x = 0; x < ART_W; ++x) {
      uint16_t p = line[x];
      uint16_t r = (p >> 11) & 0x1F;
      uint16_t g = (p >> 5)  & 0x3F;
      uint16_t b =  p        & 0x1F;
      r = (uint16_t)((r * keep) >> 8);
      g = (uint16_t)((g * keep) >> 8);
      b = (uint16_t)((b * keep) >> 8);
      line[x] = (uint16_t)((r << 11) | (g << 5) | b);
    }
  }
  artScrimmed = true;
}

// ---- network (fetch task only) ------------------------------
static bool httpOpen(WiFiClientSecure& tls, HTTPClient& http,
                     const char* pathAndQuery) {
  tls.setInsecure();          // same posture as provisioning.cpp
  char url[320];
  snprintf(url, sizeof(url), "https://%s:%u%s",
           RELAY_HOST, (unsigned)RELAY_PORT, pathAndQuery);
  http.setReuse(false);
  http.setTimeout(8000);
  if (!http.begin(tls, url)) return false;
  http.addHeader("Authorization", String("Bearer ") + provisionToken());
  return true;
}

static bool fetchMetadata() {
  char known[40];
  lockState();
  strncpy(known, np.trackId, sizeof(known) - 1);
  known[sizeof(known) - 1] = '\0';
  unlockState();

  char path[128];
  if (known[0]) snprintf(path, sizeof(path),
                         "/api/music/now?knownTrackId=%s", known);
  else          snprintf(path, sizeof(path), "/api/music/now");

  WiFiClientSecure tls;
  HTTPClient http;
  if (!httpOpen(tls, http, path)) return false;

  int rc = http.GET();
  if (rc != 200) {
    Serial.printf("[spotify] /now HTTP %d\n", rc);
    http.end();
    return false;
  }

  String body = http.getString();
  http.end();

  Serial.printf("[spotify] /now %u bytes: %s\n",
                (unsigned)body.length(), body.c_str());

  if (body.length() < 2) {
    Serial.println("[spotify] empty body - treating as failed read");
    return false;
  }

  const char*  p = body.c_str();
  const size_t n = body.length();

  bool changed = jsonFindBool(p, n, "changed", false);

  if (!changed) {
    // Compact form - only playback state moved.
    lockState();
    np.isPlaying  = jsonFindBool(p, n, "isPlaying", np.isPlaying);
    np.progressMs = jsonFindU32(p, n, "progressMs", np.progressMs);
    unlockState();
    metaDirty = true;
    return true;
  }

  if (jsonKeyIsNull(p, n, "nowPlaying")) {
    lockState();
    np = NowPlaying();                 // clears trackId, valid = false
    unlockState();
    metaDirty = true;
    artValid  = false;
    artDirty  = true;
    artTrackId[0] = '\0';
    return true;
  }

  lockState();
  copyField(p, n, "trackId", np.trackId, sizeof(np.trackId));
  copyField(p, n, "title",   np.title,   sizeof(np.title));
  copyField(p, n, "artist",  np.artist,  sizeof(np.artist));
  copyField(p, n, "album",   np.album,   sizeof(np.album));
  np.isPlaying  = jsonFindBool(p, n, "isPlaying", false);
  np.progressMs = jsonFindU32(p, n, "progressMs", 0);
  np.durationMs = jsonFindU32(p, n, "durationMs", 0);
  np.valid      = (np.trackId[0] != '\0');
  Serial.printf("[spotify] %s - %s (%s)\n",
                np.title, np.artist, np.isPlaying ? "playing" : "paused");
  unlockState();

  metaDirty = true;
  return true;
}

static bool fetchArt() {
  if (!artBuf) return false;

  char want[40];
  lockState();
  strncpy(want, np.trackId, sizeof(want) - 1);
  want[sizeof(want) - 1] = '\0';
  unlockState();
  if (!want[0]) return false;

  char path[160];
  snprintf(path, sizeof(path),
           "/api/music/art?w=%d&h=%d&fmt=rgb565&trackId=%s",
           ART_W, ART_H, want);

  WiFiClientSecure tls;
  HTTPClient http;
  if (!httpOpen(tls, http, path)) return false;

  int rc = http.GET();

  if (rc == 404) {                     // track genuinely has no artwork
    Serial.println("[spotify] no artwork for this track");
    http.end();
    artValid = false;
    artDirty = true;
    return true;
  }
  if (rc != 200) {
    Serial.printf("[spotify] /art HTTP %d\n", rc);
    http.end();
    return false;
  }

  int len = http.getSize();
  if (len != (int)ART_BYTES) {
    Serial.printf("[spotify] art size %d, expected %u - refusing\n",
                  len, (unsigned)ART_BYTES);
    http.end();
    return false;
  }

  //  Read straight into the reusable buffer. Never getString() here -
  //  that would be a second 200KB allocation on top of this one.
  WiFiClient* stream = http.getStreamPtr();
  uint8_t* dst = (uint8_t*)artBuf;
  size_t   got = 0;
  uint32_t lastData = millis();

  while (got < ART_BYTES && http.connected()) {
    size_t avail = stream->available();
    if (avail) {
      size_t room = ART_BYTES - got;
      if (avail > room) avail = room;
      int r = stream->readBytes(dst + got, avail);
      if (r > 0) { got += (size_t)r; lastData = millis(); }
    } else {
      if (millis() - lastData > 5000) break;
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  http.end();

  if (got != ART_BYTES) {
    Serial.printf("[spotify] art truncated %u/%u\n",
                  (unsigned)got, (unsigned)ART_BYTES);
    return false;
  }

  artScrimmed = false;
  applyScrim();

  strncpy(artTrackId, want, sizeof(artTrackId) - 1);
  artTrackId[sizeof(artTrackId) - 1] = '\0';
  artValid = true;
  artDirty = true;
  Serial.printf("[spotify] art loaded %u bytes\n", (unsigned)got);
  return true;
}

static void fetchTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    Serial.printf("[spotify] pre-fetch heap=%u largest=%u stack_hw=%u\n",
              (unsigned)ESP.getFreeHeap(),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
              (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    fetchBusy = true;

    if (fetchMetadata()) {
      bool needArt;
      lockState();
      needArt = np.valid && (strcmp(np.trackId, artTrackId) != 0);
      unlockState();
      if (needArt) fetchArt();
    }

    fetchBusy = false;
  }
}

static void requestFetch() {
  if (fetchBusy || !fetchTaskHandle) return;
  if (WiFi.status() != WL_CONNECTED)  return;
  xTaskNotifyGive(fetchTaskHandle);
}

// ---- drawing (main loop only) -------------------------------
static void drawIdle() {
  auto& lcd = boardDisplay();
  lcd.fillRect(0, ART_Y, lcd.width(), lcd.height() - ART_Y, TFT_BLACK);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(120, 130, 142), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString("Nothing playing", lcd.width() / 2, ART_Y + ART_H / 2);
  lcd.setTextDatum(top_left);
  lcd.setTextSize(1);
}

static void drawArt() {
  auto& lcd = boardDisplay();
  if (!artValid || !artBuf) {
    lcd.fillRect(ART_X, ART_Y, ART_W, ART_H, TFT_BLACK);
    return;
  }
  lcd.setSwapBytes(ART_SWAP_BYTES);
  lcd.pushImage(ART_X, ART_Y, ART_W, ART_H, artBuf);
}

static void drawOverlayText(const NowPlaying& s) {
  auto& lcd = boardDisplay();
  int y = ART_Y + ART_H - SCRIM_H + 20;

  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
  lcd.setTextColor(TFT_WHITE);
  lcd.drawString(s.title, TEXT_LEFT, y);

  y += 28;
  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(210, 214, 220));
  lcd.drawString(s.artist, TEXT_LEFT, y);

  y += 16;
  lcd.setTextColor(lcd.color565(150, 158, 168));
  lcd.drawString(s.album, TEXT_LEFT, y);

  //  Pause glyph, top-right of the art. Only drawn when paused - a
  //  permanent "playing" marker would just be clutter. The dark plate
  //  matters: white bars alone vanish on a pale album cover.
  if (!s.isPlaying) {
    int px = ART_X + ART_W - 44, py = ART_Y + 12;
    lcd.fillRoundRect(px - 8, py - 6, 36, 34, 6, lcd.color565(0, 0, 0));
    lcd.fillRect(px,     py, 6, 22, TFT_WHITE);
    lcd.fillRect(px + 11, py, 6, 22, TFT_WHITE);
  }
}

// ---- public API ---------------------------------------------
void spotifyBegin() {
  stateMux = xSemaphoreCreateMutex();

  spotifyPrefs.begin("spotify", false);
  pollIntervalMs = spotifyPrefs.getUInt("poll", 15000);
  spotifyPrefs.end();
  if (pollIntervalMs < 10000) pollIntervalMs = 15000;

  artBuf = (uint16_t*)ps_malloc(ART_BYTES);
  if (!artBuf) Serial.println("[spotify] PSRAM alloc failed - art disabled");
  else Serial.printf("[spotify] art buffer %u bytes in PSRAM\n",
                     (unsigned)ART_BYTES);

  //  Core 0. The audio path and WebSocket live on core 1 - keep a
  //  multi-second TLS fetch away from them.
  xTaskCreatePinnedToCore(fetchTask, "spotify", 16384, nullptr,
                          1, &fetchTaskHandle, 0);
}

void spotifyEnterView() {
  viewActive   = true;
  forceRepaint = true;
  lastPollMs   = millis();
  requestFetch();                      // don't wait out the interval
}

void spotifyExitView() {
  viewActive = false;                  // relay is free to go dormant
}

void spotifyInvalidate() { forceRepaint = true; }

void spotifyTick() {
  if (!viewActive) return;

  if (millis() - lastPollMs >= pollIntervalMs) {
    lastPollMs = millis();
    requestFetch();
  }

  NowPlaying snap;
  lockState();
  snap = np;
  unlockState();

  //  Nothing here repaints on a timer. The view is entirely event
  //  driven: it draws when the track changes, when the play state
  //  moves, or when new artwork lands. Between those it is static -
  //  which is the same behaviour the e-ink frame will need.
  //
  //  A play-state change forces the full path on purpose. The pause
  //  glyph is painted straight onto the artwork, so the only way to
  //  erase it is to push the art again - the buffer is already in
  //  PSRAM, so that costs one SPI blit and nothing else.
  bool trackChanged = (strcmp(snap.trackId, drawnTrackId) != 0);
  bool stateChanged = (snap.isPlaying != drawnIsPlaying);

  bool full = forceRepaint || artDirty || trackChanged ||
              (metaDirty && stateChanged);

  if (full) {
    if (!snap.valid) {
      drawIdle();
    } else {
      drawArt();
      drawOverlayText(snap);
    }
    strncpy(drawnTrackId, snap.trackId, sizeof(drawnTrackId) - 1);
    drawnTrackId[sizeof(drawnTrackId) - 1] = '\0';
    drawnIsPlaying = snap.isPlaying;
    forceRepaint = false;
    artDirty     = false;
    metaDirty    = false;
    return;
  }

  metaDirty = false;                   // nothing visible moved
}

uint32_t spotifyGetPollIntervalMs() { return pollIntervalMs; }

void spotifySetPollIntervalMs(uint32_t ms) {
  pollIntervalMs = ms;
  spotifyPrefs.begin("spotify", false);
  spotifyPrefs.putUInt("poll", ms);
  spotifyPrefs.end();
}

#else   // ------- other boards: no-op stubs -------------------

const uint32_t SPOTIFY_POLL_STEPS[] = { 15000 };
const uint8_t  SPOTIFY_POLL_STEP_COUNT = 1;

void spotifyBegin()      {}
void spotifyEnterView()  {}
void spotifyExitView()   {}
void spotifyTick()       {}
void spotifyInvalidate() {}
uint32_t spotifyGetPollIntervalMs() { return 15000; }
void spotifySetPollIntervalMs(uint32_t) {}

#endif
