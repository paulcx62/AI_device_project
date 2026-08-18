// ============================================================
//  weather.cpp
// ============================================================

#include "weather.h"
#include "board.h"
#include "relay.h"
#include "json_scan.h"

static bool haveData = false;
static bool dirty = true;
static uint32_t fetchedAtMs = 0;
static uint32_t requestedAtMs = 0;

// Don't hammer the relay: the forecast doesn't change by the second.
static const uint32_t CACHE_MS = 10UL * 60UL * 1000UL;
static const uint32_t RETRY_MS = 15000;

static float tempNow = 0, tempMax = 0, tempMin = 0, wind = 0;
static int code = 0;
static char place[24] = "";

void weatherBegin() {
  haveData = false;
  dirty = true;
}

bool weatherDirty() {
  bool d = dirty;
  dirty = false;
  return d;
}

void weatherRequest(bool force) {
  uint32_t now = millis();

  if (!force && haveData && (now - fetchedAtMs < CACHE_MS)) {
    Serial.println("[weather] cached, not requesting");
    return;
  }
  if (!force && requestedAtMs && (now - requestedAtMs < RETRY_MS)) {
    Serial.println("[weather] request already in flight");
    return;
  }

  requestedAtMs = now;
  bool sent = relayRequestData("weather");
  Serial.printf("[weather] request %s\n", sent ? "sent" : "FAILED TO SEND");
}

// Fields arrive as flat strings so the device still needs no JSON
// parser - the relay formats them that way deliberately.
static float fieldFloat(const char* payload, size_t len, const char* key,
                        float fallback) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindString(payload, len, key, &v, &n)) return fallback;
  char buf[16];
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, v, n);
  buf[n] = '\0';
  return atof(buf);
}

void weatherOnData(const char* payload, size_t len) {
  tempNow = fieldFloat(payload, len, "tempNow", 0);
  tempMax = fieldFloat(payload, len, "tempMax", 0);
  tempMin = fieldFloat(payload, len, "tempMin", 0);
  wind    = fieldFloat(payload, len, "wind", 0);
  code    = (int)fieldFloat(payload, len, "code", 0);

  const char* p = nullptr; size_t n = 0;
  if (jsonFindString(payload, len, "place", &p, &n)) {
    if (n >= sizeof(place)) n = sizeof(place) - 1;
    memcpy(place, p, n);
    place[n] = '\0';
  }

  haveData = true;
  dirty = true;
  fetchedAtMs = millis();
  Serial.printf("[weather] %.1fC (%.0f/%.0f) code %d wind %.0f  %s\n",
                tempNow, tempMax, tempMin, code, wind, place);
}

// WMO interpretation codes
static const char* describe(int c) {
  if (c == 0) return "Clear";
  if (c == 1) return "Mostly clear";
  if (c == 2) return "Partly cloudy";
  if (c == 3) return "Overcast";
  if (c == 45 || c == 48) return "Fog";
  if (c >= 51 && c <= 57) return "Drizzle";
  if (c >= 61 && c <= 67) return "Rain";
  if (c >= 71 && c <= 77) return "Snow";
  if (c >= 80 && c <= 82) return "Showers";
  if (c == 85 || c == 86) return "Snow showers";
  if (c >= 95) return "Thunderstorm";
  return "Unknown";
}

// ---- procedural icons: no image files, no SD card ----
static void iconSun(int cx, int cy, float sc, uint16_t col) {
  auto& lcd = boardDisplay();
  int r = (int)(20 * sc);
  lcd.fillCircle(cx, cy, r, col);
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4.0f;
    lcd.drawLine(cx + (int)(cosf(a) * r * 1.45f), cy + (int)(sinf(a) * r * 1.45f),
                 cx + (int)(cosf(a) * r * 1.95f), cy + (int)(sinf(a) * r * 1.95f), col);
    lcd.drawLine(cx + (int)(cosf(a) * r * 1.45f) + 1, cy + (int)(sinf(a) * r * 1.45f),
                 cx + (int)(cosf(a) * r * 1.95f) + 1, cy + (int)(sinf(a) * r * 1.95f), col);
  }
}

static void iconCloud(int cx, int cy, float sc, uint16_t col) {
  auto& lcd = boardDisplay();
  int r = (int)(16 * sc);
  lcd.fillCircle(cx - r, cy, r, col);
  lcd.fillCircle(cx + r, cy, (int)(r * 0.85f), col);
  lcd.fillCircle(cx, cy - (int)(r * 0.7f), (int)(r * 1.15f), col);
  lcd.fillRect(cx - r, cy, r * 2, r, col);
}

static void iconDrops(int cx, int cy, float sc, uint16_t col, int n) {
  auto& lcd = boardDisplay();
  int step = (int)(14 * sc);
  for (int i = 0; i < n; i++) {
    int x = cx - step + i * step;
    lcd.fillCircle(x, cy + (int)(6 * sc), (int)(2.5f * sc), col);
    lcd.drawLine(x, cy, x, cy + (int)(9 * sc), col);
  }
}

static void iconFlakes(int cx, int cy, float sc, uint16_t col, int n) {
  auto& lcd = boardDisplay();
  int step = (int)(14 * sc), r = (int)(4 * sc);
  for (int i = 0; i < n; i++) {
    int x = cx - step + i * step, y = cy + (int)(7 * sc);
    lcd.drawLine(x - r, y, x + r, y, col);
    lcd.drawLine(x, y - r, x, y + r, col);
    lcd.drawLine(x - r/2, y - r/2, x + r/2, y + r/2, col);
    lcd.drawLine(x - r/2, y + r/2, x + r/2, y - r/2, col);
  }
}

static void iconBolt(int cx, int cy, float sc, uint16_t col) {
  auto& lcd = boardDisplay();
  int h = (int)(16 * sc), w = (int)(7 * sc);
  lcd.fillTriangle(cx, cy - h, cx - w, cy + 2, cx + 1, cy + 2, col);
  lcd.fillTriangle(cx + w, cy - 2, cx - 1, cy - 2, cx - 2, cy + h, col);
}

static void drawIcon(int c, int cx, int cy, float sc) {
  auto& lcd = boardDisplay();
  const uint16_t SUN   = lcd.color565(255, 205, 60);
  const uint16_t CLOUD = lcd.color565(205, 215, 228);
  const uint16_t DARK  = lcd.color565(130, 142, 158);
  const uint16_t WATER = lcd.color565(80, 175, 245);
  const uint16_t SNOW  = lcd.color565(225, 240, 255);
  const uint16_t BOLT  = lcd.color565(255, 220, 90);

  if (c == 0 || c == 1) {
    iconSun(cx, cy, sc, SUN);
  } else if (c == 2) {
    iconSun(cx + (int)(16 * sc), cy - (int)(12 * sc), sc * 0.7f, SUN);
    iconCloud(cx - (int)(4 * sc), cy + (int)(6 * sc), sc, CLOUD);
  } else if (c == 3) {
    iconCloud(cx + (int)(8 * sc), cy - (int)(4 * sc), sc * 0.8f, DARK);
    iconCloud(cx - (int)(6 * sc), cy + (int)(4 * sc), sc, CLOUD);
  } else if (c == 45 || c == 48) {
    iconCloud(cx, cy - (int)(6 * sc), sc, DARK);
    for (int i = 0; i < 3; i++) {
      int y = cy + (int)((10 + i * 8) * sc);
      lcd.drawFastHLine(cx - (int)(24 * sc), y, (int)(48 * sc), CLOUD);
    }
  } else if ((c >= 51 && c <= 67) || (c >= 80 && c <= 82)) {
    iconCloud(cx, cy - (int)(8 * sc), sc, CLOUD);
    iconDrops(cx, cy + (int)(14 * sc), sc, WATER, c >= 61 ? 3 : 2);
  } else if ((c >= 71 && c <= 77) || c == 85 || c == 86) {
    iconCloud(cx, cy - (int)(8 * sc), sc, CLOUD);
    iconFlakes(cx, cy + (int)(14 * sc), sc, SNOW, 3);
  } else if (c >= 95) {
    iconCloud(cx, cy - (int)(8 * sc), sc, DARK);
    iconBolt(cx, cy + (int)(18 * sc), sc, BOLT);
  } else {
    iconCloud(cx, cy, sc, CLOUD);
  }
}

void weatherDraw(int x, int y, int w, int h) {
  auto& lcd = boardDisplay();
  lcd.fillRect(x, y, w, h, TFT_BLACK);

  if (!haveData) {
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(lcd.color565(120, 132, 146), TFT_BLACK);
    lcd.setTextSize(2);
    lcd.drawString(millis() - requestedAtMs < RETRY_MS ? "Fetching..."
                                                       : "No data",
                   x + w / 2, y + h / 2);
    lcd.setTextDatum(top_left);
    return;
  }

  int cx = x + w / 2;

  // Everything below is positioned as a FRACTION of the available
  // height rather than at fixed offsets. The fixed layout was built
  // for the handheld's 320x480 and ran a hundred pixels off the
  // bottom of the Core2's 320x240.
  bool tight = (h < 300);
  float sc = tight ? 0.75f : 1.4f;

  int iconY  = y + (tight ? 36  : 70);
  int tempY  = y + (tight ? 88  : 170);
  int descY  = y + (tight ? 118 : 216);
  int hiloY  = y + (tight ? 138 : 246);
  int windY  = y + (tight ? 152 : 262);
  int placeY = y + (tight ? 166 : 282);

  drawIcon(code, cx, iconY, sc);

  char buf[32];
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(245, 248, 252), TFT_BLACK);
  lcd.setTextSize(tight ? 4 : 6);
  snprintf(buf, sizeof(buf), "%.0f", tempNow);
  lcd.drawString(buf, cx - 12, tempY);

  int tw = lcd.textWidth(buf) * (tight ? 2 : 3);
  lcd.setTextSize(2);
  lcd.drawString("C", cx - 12 + tw / 2 + 16, tempY - (tight ? 12 : 20));

  lcd.setTextColor(lcd.color565(0, 190, 255), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString(describe(code), cx, descY);

  lcd.setTextColor(lcd.color565(150, 162, 176), TFT_BLACK);
  lcd.setTextSize(1);
  snprintf(buf, sizeof(buf), "High %.0f    Low %.0f", tempMax, tempMin);
  lcd.drawString(buf, cx, hiloY);
  snprintf(buf, sizeof(buf), "Wind %.0f km/h", wind);
  lcd.drawString(buf, cx, windY);
  if (place[0]) lcd.drawString(place, cx, placeY);

  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}
