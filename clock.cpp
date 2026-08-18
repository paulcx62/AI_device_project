// ============================================================
//  clock.cpp
// ============================================================

#include "clock.h"
#include "board.h"
#include "relay.h"
#include "json_scan.h"
#include <time.h>

static bool haveTime = false;
static uint32_t requestedAtMs = 0;
static const uint32_t RETRY_MS = 15000;

// Re-sync even when the RTC already holds a plausible time.
//
// Previously the device asked only if the clock looked unset, so
// once it had ANY time it never asked again - and a timezone
// change on the relay could never reach it. A battery-backed clock
// also drifts, so treating "has a time" as "has the right time"
// was wrong twice over.
static bool syncedThisSession = false;
static uint32_t lastSyncMs = 0;
static const uint32_t RESYNC_MS = 6UL * 60UL * 60UL * 1000UL;   // 6 hours

// ---- stopwatch ----
//  Driven by millis(), NOT the RTC: it needs millisecond resolution
//  and must not jump if the clock is corrected mid-run.
static bool swRunning = false;
static uint32_t swStartedMs = 0;
static uint32_t swAccumulatedMs = 0;

// ---- layout, filled in by clockDraw ----
static int faceCx = 0, faceCy = 0, faceR = 0;
static int btnY = 0, btnH = 44;
static int swY = 0, swH = 42;      // stopwatch band
static int btnStartX = 0, btnResetX = 0, btnW = 0;

static uint32_t lastDrawMs = 0;
static int lastSecond = -1;

// The face outline, hour marks and buttons don't change from second
// to second. Redrawing them with the hands makes the outline flash
// and leaves old button text behind, so they're painted once and
// then left alone.
static bool staticDrawn = false;
static bool lastRunning = false;

void clockInvalidate() { staticDrawn = false; }

void clockBegin() {
  struct tm t;
  haveTime = boardHasCap(CAP_RTC) && boardRtcRead(t);
  Serial.printf("[clock] rtc %s\n", haveTime ? "has time" : "needs setting");
}

bool clockHasTime() { return haveTime; }

void clockRequestTime(bool force) {
  // Ask once per session regardless of what the RTC claims, then
  // periodically after that.
  bool due = force || !syncedThisSession ||
             (millis() - lastSyncMs > RESYNC_MS);
  if (!due) return;

  // Rate-limit retries so a failing relay is not hammered.
  if (!force && requestedAtMs && (millis() - requestedAtMs < RETRY_MS)) return;

  requestedAtMs = millis();
  relayRequestData("time");
}

void clockOnData(const char* payload, size_t len) {
  const char* v = nullptr; size_t n = 0;
  if (!jsonFindString(payload, len, "epoch", &v, &n)) {
    Serial.println("[clock] time reply had no epoch field");
    return;
  }
  char buf[20];
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, v, n);
  buf[n] = '\0';

  // Epoch arrives already offset to local time by the relay, so the
  // device never has to know about time zones or summer time - which
  // would otherwise mean shipping a zone database in firmware.
  time_t epoch = (time_t)atoll(buf);
  struct tm t;
  gmtime_r(&epoch, &t);

  if (boardRtcWrite(t)) {
    haveTime = true;
    syncedThisSession = true;
    lastSyncMs = millis();
    Serial.printf("[clock] set to %02d:%02d:%02d %02d/%02d/%04d\n",
                  t.tm_hour, t.tm_min, t.tm_sec,
                  t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
  } else {
    Serial.println("[clock] RTC write failed");
  }
}

bool clockNeedsRedraw() {
  // A running stopwatch wants ~10fps; otherwise once a second is
  // plenty, and a stopped clock at rest needs nothing at all.
  uint32_t interval = swRunning ? 100 : 250;
  if (millis() - lastDrawMs < interval) return false;

  if (swRunning) return true;

  struct tm t;
  if (boardRtcRead(t) && t.tm_sec != lastSecond) return true;
  return false;
}

static uint32_t stopwatchMs() {
  return swAccumulatedMs + (swRunning ? millis() - swStartedMs : 0);
}

bool clockHandleTouch(int x, int y) {
  // Tap the clock face to force a re-sync - useful after changing
  // the timezone on the relay, rather than waiting six hours.
  {
    int dx = x - faceCx, dy = y - faceCy;
    if (faceR > 0 && (dx * dx + dy * dy) <= faceR * faceR) {
      Serial.println("[clock] manual re-sync");
      clockRequestTime(true);
      return true;
    }
  }

  if (y < btnY || y > btnY + btnH) return false;

  if (x >= btnStartX && x <= btnStartX + btnW) {
    if (swRunning) {
      swAccumulatedMs += millis() - swStartedMs;
      swRunning = false;
    } else {
      swStartedMs = millis();
      swRunning = true;
    }
    boardHaptic(1);
    return true;
  }

  if (x >= btnResetX && x <= btnResetX + btnW) {
    swRunning = false;
    swAccumulatedMs = 0;
    boardHaptic(2);
    return true;
  }
  return false;
}

// ---- drawing ----
static void drawHand(int cx, int cy, float angle, int len, int thick,
                     uint16_t colour) {
  auto& lcd = boardDisplay();
  float s = sinf(angle), c = -cosf(angle);
  int x = cx + (int)(s * len), y = cy + (int)(c * len);
  for (int o = -(thick / 2); o <= thick / 2; o++) {
    lcd.drawLine(cx + o, cy, x + o, y, colour);
    if (thick > 2) lcd.drawLine(cx, cy + o, x, y + o, colour);
  }
}

static void drawButtons() {
  auto& lcd = boardDisplay();

  // Fill before stroking: without this, "Start" leaves its tail
  // behind when it becomes the shorter "Stop".
  lcd.fillRoundRect(btnStartX, btnY, btnW, btnH, 8, TFT_BLACK);
  lcd.drawRoundRect(btnStartX, btnY, btnW, btnH, 8,
                    swRunning ? lcd.color565(200, 120, 90)
                              : lcd.color565(90, 180, 120));
  lcd.setTextDatum(middle_center);
  lcd.setTextSize(2);
  lcd.setTextColor(swRunning ? lcd.color565(255, 180, 140)
                             : lcd.color565(150, 240, 190), TFT_BLACK);
  lcd.drawString(swRunning ? "Stop" : "Start",
                 btnStartX + btnW / 2, btnY + btnH / 2);

  lcd.fillRoundRect(btnResetX, btnY, btnW, btnH, 8, TFT_BLACK);
  lcd.drawRoundRect(btnResetX, btnY, btnW, btnH, 8, lcd.color565(90, 102, 116));
  lcd.setTextColor(lcd.color565(190, 200, 212), TFT_BLACK);
  lcd.drawString("Reset", btnResetX + btnW / 2, btnY + btnH / 2);
  lcd.setTextDatum(top_left);
  lastRunning = swRunning;
}

void clockDraw(int x, int y, int w, int h) {
  auto& lcd = boardDisplay();
  lastDrawMs = millis();

  struct tm t;
  bool ok = boardRtcRead(t);
  if (ok) lastSecond = t.tm_sec;

  // Lay out from the height ACTUALLY available, not a fixed face
  // size. A 116px radius suits the handheld's 320x480 but runs off
  // the bottom of the Core2's 320x240 - the buttons ended up below
  // the screen entirely.
  //
  // Everything below the face has a fixed cost; the face gets
  // whatever is left.
  // Short screens get tighter furniture as well as a smaller face -
  // shrinking only the face is not enough on 320x240.
  bool tight = (h < 300);
  const int DIGITAL_H   = tight ? 22 : 30;
  const int STOPWATCH_H = tight ? 32 : 42;
  const int BUTTON_H    = tight ? 36 : 44;
  const int GAPS        = tight ? 10 : 24;

  int forFace = h - DIGITAL_H - STOPWATCH_H - BUTTON_H - GAPS;
  int maxByWidth = (w < 260 ? w : 260) / 2 - 14;
  faceR = forFace / 2;
  if (faceR > maxByWidth) faceR = maxByWidth;
  if (faceR < 26) faceR = 26;

  faceCx = x + w / 2;
  faceCy = y + faceR + 8;

  swY = faceCy + faceR + DIGITAL_H;
  swH = STOPWATCH_H;
  btnW = (w - 48) / 2;
  btnStartX = x + 16;
  btnResetX = btnStartX + btnW + 16;
  btnY = swY + STOPWATCH_H;
  btnH = BUTTON_H;

  // ---- static parts: once per visit, not once per second ----
  if (!staticDrawn) {
    lcd.fillRect(x, y, w, h, TFT_BLACK);

    lcd.drawCircle(faceCx, faceCy, faceR, lcd.color565(70, 82, 96));
    lcd.drawCircle(faceCx, faceCy, faceR - 1, lcd.color565(45, 54, 64));

    for (int i = 0; i < 12; i++) {
      float a = i * PI / 6.0f;
      bool major = (i % 3) == 0;
      int r1 = faceR - (major ? 14 : 8), r2 = faceR - 3;
      uint16_t col = major ? lcd.color565(200, 212, 226)
                           : lcd.color565(90, 102, 116);
      lcd.drawLine(faceCx + (int)(sinf(a) * r1), faceCy - (int)(cosf(a) * r1),
                   faceCx + (int)(sinf(a) * r2), faceCy - (int)(cosf(a) * r2), col);
    }

    drawButtons();
    staticDrawn = true;
  }

  // ---- hands: clear only INSIDE the marks, so the outline stays ----
  const int inner = faceR - 16;
  lcd.fillCircle(faceCx, faceCy, inner, TFT_BLACK);

  if (!ok) {
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(lcd.color565(120, 132, 146), TFT_BLACK);
    lcd.setTextSize(2);
    lcd.drawString(millis() - requestedAtMs < RETRY_MS ? "Setting..."
                                                       : "No time",
                   faceCx, faceCy);
    lcd.setTextDatum(top_left);
  } else {
    float hourA = (t.tm_hour % 12 + t.tm_min / 60.0f) * PI / 6.0f;
    float minA  = (t.tm_min + t.tm_sec / 60.0f) * PI / 30.0f;
    float secA  = t.tm_sec * PI / 30.0f;

    // Kept inside `inner` so the clear never eats the hour marks.
    drawHand(faceCx, faceCy, hourA, inner * 0.55f, 5, lcd.color565(235, 240, 246));
    drawHand(faceCx, faceCy, minA,  inner * 0.80f, 3, lcd.color565(235, 240, 246));
    drawHand(faceCx, faceCy, secA,  inner * 0.92f, 1, lcd.color565(255, 90, 90));
    lcd.fillCircle(faceCx, faceCy, 4, lcd.color565(255, 90, 90));
  }

  // ---- digital time ----
  lcd.fillRect(x, faceCy + faceR, w, swY - (faceCy + faceR), TFT_BLACK);
  if (ok) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(lcd.color565(235, 240, 246), TFT_BLACK);
    // Sits between the face and the stopwatch band. Centred in that
    // gap rather than at a fixed offset, so it cannot creep into
    // either when the layout tightens.
    lcd.setTextSize(faceR > 70 ? 3 : 2);
    lcd.drawString(buf, faceCx, (faceCy + faceR + swY) / 2);
    lcd.setTextDatum(top_left);
    lcd.setTextSize(2);
  }

  // ---- stopwatch readout ----
  // Clear exactly its own band. A fixed 40px rect was taller than
  // the 32px the tight layout allots, so it clipped the digital
  // time above and the buttons below.
  lcd.fillRect(x, swY, w, swH, TFT_BLACK);
  uint32_t ms = stopwatchMs();
  char sw[24];
  snprintf(sw, sizeof(sw), "%02u:%02u.%u",
           (unsigned)(ms / 60000), (unsigned)((ms / 1000) % 60),
           (unsigned)((ms / 100) % 10));
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(swRunning ? lcd.color565(80, 255, 140)
                             : lcd.color565(190, 200, 212), TFT_BLACK);
  // Sized to fit the band: 3 is 21px tall, which leaves margin
  // inside 32px; 4 would not.
  lcd.setTextSize(swH > 36 ? 4 : 3);
  lcd.drawString(sw, x + w / 2, swY + swH / 2);
  lcd.setTextSize(2);
  lcd.setTextDatum(top_left);

  // Buttons only when the label actually changes.
  if (swRunning != lastRunning) drawButtons();
}
