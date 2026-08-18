// ============================================================
//  main.cpp - shared across every board
// ============================================================
//  STAGE 4: board + relay + audio + capture and turn taking.
//
//  The device is now functionally complete: wake word or touch
//  opens the mic, the relay decides when the turn ends, the reply
//  plays, and in conversation mode the mic reopens by itself.
//
//  Stage 5 replaces this placeholder UI with the orb.
//
//  Migration order (see README):
//    1. board smoke test        DONE
//    2. relay + device.hello    DONE
//    3. PCM ring + playback     DONE
//    4. capture + turn taking   <- you are here
//    5. orb + UI
// ============================================================

#include <Arduino.h>
#include "board.h"
#include "relay.h"
#include "audio.h"
#include "conversation.h"
#include "orb.h"
#include "transcript.h"
#include "weather.h"
#include "provisioning.h"
#include "clock.h"
#include "timer.h"
#include <Preferences.h>
#include "spotify_widget.h"

static const uint32_t SAMPLE_RATE = 24000;

// ------------------------------------------------------------
//  Sleep
// ------------------------------------------------------------
//  The handheld lives in a pocket, so the screen is OFF by default
//  and touch is ignored entirely while asleep. Without that, a
//  pocket press starts a conversation and the device talks into
//  your coat. The wake button is the only way in or out.
//
//  This sleeps the SCREEN, not the device: the relay stays
//  connected, so waking is instant rather than a reconnect.
// ------------------------------------------------------------
static const uint32_t AUTO_SLEEP_MS = 60000;   // idle timeout
static const uint8_t  SCREEN_BRIGHTNESS = 200;

// ------------------------------------------------------------
//  Swipe down from the top edge = sleep
// ------------------------------------------------------------
//  Only the top strip is gesture-sensitive. Everywhere else acts
//  on press-down, because talking is the constant gesture and it
//  should feel instant. In the strip we WAIT for release and then
//  decide: moved down far enough, it's a swipe; otherwise it was
//  a tap and gets handled normally.
//
//  SWIPE_TO_WAKE stays false deliberately. The screen sleeps so a
//  pocket can't start a conversation, and a swipe is precisely
//  what fabric does to a capacitive panel while you walk. Waking
//  is the button's job.
// ------------------------------------------------------------
static const int  SWIPE_ZONE_H  = 60;    // top strip that starts a gesture
static const int  SWIPE_MIN_DY  = 90;    // travel to SLEEP
static const bool SWIPE_TO_WAKE = true;

// Waking asks for a much longer swipe than sleeping. The asymmetry
// is the point: dismissing is deliberate either way, but waking has
// to survive a pocket, and fabric dragging across the panel produces
// short, wandering contacts rather than one long clean stroke.
//
// If it still wakes on its own, raise this before giving up on the
// gesture - and if that doesn't do it, the button remains reliable.
static const int  SWIPE_WAKE_DY = 260;

// Orb sprite edge. Sized from the narrower screen dimension so the
// same code suits 320x240 and 320x480.
static int orbSize = 0;

// ------------------------------------------------------------
//  Views
// ------------------------------------------------------------
//  ORB   - the orb owns the screen, status above, hint below.
//  TEXT  - the orb shrinks to a header badge and the transcript
//          fills the rest.
//
//  Tapping the ORB always talks, in either view. Tapping anywhere
//  else swaps view. Keeping the talk target on the orb means the
//  gesture never changes meaning.
// ------------------------------------------------------------
//  HOME     - the orb owns the screen. This is where the device lives.
//  MENU     - a grid of widget tiles.
//  Others   - one widget each, reached from the menu.
//
//  Tapping the ORB always talks, from HOME. Tapping elsewhere on
//  HOME opens the menu. Every non-home view has a back chevron in
//  the top-left, so there is exactly one way back and it never moves.
enum ViewMode : uint8_t {
  VIEW_HOME = 0, VIEW_MENU, VIEW_SETTINGS, VIEW_TRANSCRIPT,
  VIEW_WEATHER, VIEW_CLOCK, VIEW_SETUP, VIEW_SPOTIFY
};
static ViewMode view = VIEW_HOME;

// Wiping the pairing asks twice. Changing the network does not -
// that is recoverable in a minute, whereas the other needs a code.
static bool forgetArmed = false;

struct MenuTile { const char* label; ViewMode target; bool ready; };
static const MenuTile TILES[] = {
  { "Settings",   VIEW_SETTINGS,   true  },
  { "Setup",      VIEW_SETUP,      true  },
  { "Transcript", VIEW_TRANSCRIPT, true  },
  { "Weather",    VIEW_WEATHER,    true  },
  { "Clock",      VIEW_CLOCK,      true  },
  { "Music",      VIEW_SPOTIFY,    true  },
};
static const uint8_t TILE_COUNT = sizeof(TILES) / sizeof(TILES[0]);

static const int BACK_W = 56, BACK_H = 40;   // top-left chevron target

// Menu button, top-right on the home screen.
//
// The launcher is secondary: talking is what this device is for, so
// the orb keeps a generous target and the way out is an explicit
// button rather than "anywhere that isn't the orb". Otherwise an
// off-centre tap meant for the mic opens a widget list instead.
static const int MENU_W = 56, MENU_H = 40;

// Touch targets, kept SEPARATE from the drawn sizes above. The icons
// look right as they are; what was too small was the area you had to
// hit. Corner controls are the hardest things on a screen to press
// accurately - especially one-handed, or through a printed case - so
// they get noticeably more room than they occupy visually.
// "End" sits top-left on the home screen, mirroring where Back sits
// on every other view - so the top-left corner always means "leave
// what you are in".
//
// It only appears while a conversation is running. A long press on
// the orb would have been the obvious alternative, but telling a tap
// from a hold means waiting for release, and ending a turn is the
// gesture used constantly - it has to stay instant.
static const int END_W = 74, END_H = 40;
static const int END_HIT_W = 92, END_HIT_H = 62;

static const int BACK_HIT_W = 86, BACK_HIT_H = 62;
static const int MENU_HIT_W = 86, MENU_HIT_H = 62;
static uint8_t brightness = 200;

static int orbCentreX = 0, orbCentreY = 0, orbTouchR = 0;
static int textPanelY = 0, textPanelH = 0;

// Control bar along the bottom. Repeat lives here now; volume joins
// it next. Always visible in orb view so it needs no discovery.
static int barY = 0, barH = 44;
static int repeatX = 0, repeatW = 0;
static int volX = 0, volW = 0;          // slider track within the bar
static int detailY = 0;                 // hint line, kept clear of the bar

// Persisted so the device doesn't come back at full blast, or at a
// brightness you set in a dark room, every time it boots.
static Preferences prefs;
static uint8_t volumeLevel = 200;       // 0-255

// True from power-on until the relay session is ready. While it is
// set, the normal status and detail writers stay quiet so they can't
// paint over the splash.
static bool splashActive = true;

static bool asleep = false;
static uint32_t lastActivityMs = 0;

// ---- placeholder UI ----------------------------------------
struct StateStyle { const char* label; uint8_t r, g, b; };
static const StateStyle STYLES[] = {
  { "idle",      255, 200,   0 },
  { "listening",  40, 255,  90 },
  { "thinking",  255, 170,   0 },
  { "speaking",    0, 190, 255 },
};
static const StateStyle OFFLINE = { "offline", 200, 40, 40 };

// ------------------------------------------------------------
//  Splash
// ------------------------------------------------------------
//  Shown from power-on until the relay session is ready, which is
//  a second or two - long enough that a black screen looks like a
//  fault. The glow is the idle orb's palette, so the first thing
//  you see is recognisably the same object that greets you on the
//  home screen.
// ------------------------------------------------------------
static void drawSplash(const char* stage) {
  auto& lcd = boardDisplay();
  static bool painted = false;

  int cx = lcd.width() / 2;
  int cy = lcd.height() / 2 - 40;

  if (!painted) {
    lcd.fillScreen(TFT_BLACK);

    // Soft concentric glow - the resting orb, drawn once.
    const int R = 78;
    const int SHELLS = 14;
    for (int i = SHELLS; i >= 1; i--) {
      float f = (float)i / SHELLS;
      float mix = (1.0f - f) * (1.0f - f);
      uint8_t r = (uint8_t)(24 + (255 - 24) * mix * 0.55f);
      uint8_t g = (uint8_t)(34 + (200 - 34) * mix * 0.55f);
      uint8_t b = (uint8_t)(40 + (0   - 40) * mix * 0.55f);
      lcd.fillCircle(cx, cy, (int)(R * f), lcd.color565(r, g, b));
    }
    lcd.fillCircle(cx - 6, cy - 6, 14, lcd.color565(255, 236, 150));

    lcd.setTextDatum(middle_center);
    lcd.setTextColor(lcd.color565(240, 244, 250), TFT_BLACK);
    lcd.setTextSize(4);
    lcd.drawString("Max", cx, cy + 118);

    lcd.setTextSize(1);
    lcd.setTextColor(lcd.color565(95, 106, 120), TFT_BLACK);
    lcd.drawString(boardName(), cx, cy + 150);
    lcd.setTextDatum(top_left);
    painted = true;
  }

  // Only the stage line changes as boot progresses.
  lcd.fillRect(0, cy + 186, lcd.width(), 20, TFT_BLACK);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(140, 152, 166), TFT_BLACK);
  lcd.setTextSize(1);
  lcd.drawString(stage, cx, cy + 196);
  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}

// Status text lives in a thin band at the top; the orb owns the middle.
static void drawState(const StateStyle& st) {
  if (splashActive) return;
  auto& lcd = boardDisplay();
  // Clear only up to the menu button, or redrawing the status wipes it.
  // Clear only BETWEEN the corner controls - the End button sits to
  // the left and the menu button to the right, and a full-width
  // clear would wipe both every time the status changed.
  int left = END_HIT_W, right = lcd.width() - MENU_W - 4;
  lcd.fillRect(left, 12, right - left, 26, TFT_BLACK);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(st.r, st.g, st.b), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString(st.label, (left + right) / 2, 24);
  lcd.setTextDatum(top_left);
  boardSetLeds(st.r, st.g, st.b, 0.8f);
}

static void showDetail(const char* text) {
  if (splashActive) return;
  // The hint line lives in the gap above the home control bar. Relay
  // callbacks fire regardless of which view is up, so without this
  // guard "relay connected" and friends scribble across whatever
  // widget is on screen - the music view most visibly, since its
  // artwork sits right above that strip.
  if (view != VIEW_HOME) return;
  auto& lcd = boardDisplay();
  int y = detailY ? detailY : lcd.height() - 60;
  lcd.fillRect(0, y - 9, lcd.width(), 18, TFT_BLACK);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(TFT_DARKGREY, TFT_BLACK);
  lcd.setTextSize(1);
  lcd.drawString(text, lcd.width() / 2, y);
  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}

// Lay out whichever view is active. Called on wake and on switch.
static void drawControlBar();
static void drawMenu();
static void drawSettings();
static void drawSetup();
static void drawBrightnessSlider();
static void drawTitle(const char* title);
static void drawBack();
static void drawMenuButton();
static void drawTimerAlarm();
static void drawEndButton();

static void applyView() {
  auto& lcd = boardDisplay();
  lcd.fillScreen(TFT_BLACK);

  barY = lcd.height() - barH - 6;
  repeatX = 8;
  repeatW = 104;
  volX = repeatX + repeatW + 12;
  volW = lcd.width() - volX - 12;
  detailY = barY - 14;

  if (view == VIEW_HOME) {
    orbCentreX = lcd.width() / 2;
    // Centred in the gap between the status band and the bar,
    // rather than on the screen - otherwise it sits low and the
    // touch circle overlaps the controls.
    orbCentreY = (44 + (barY - 8)) / 2;
    orbTouchR  = (orbSize / 2) + 8;
    orbSetScale(1.0f);
    textPanelH = 0;
    orbSetPosition(orbCentreX, orbCentreY);
    orbInvalidate();
    drawState(STYLES[conversationState()]);
    drawControlBar();
    drawMenuButton();
    drawEndButton();

  } else if (view == VIEW_TRANSCRIPT) {
    // The orb shrinks to a badge so state is never lost from sight.
    orbCentreX = lcd.width() - 40;
    orbCentreY = BACK_H / 2 + 4;
    orbTouchR  = 0;                 // not a talk target in this view
    orbSetScale(0.16f);
    textPanelY = 64;
    textPanelH = lcd.height() - textPanelY - 16;
    orbSetPosition(orbCentreX, orbCentreY);
    orbInvalidate();
    drawTitle("Transcript");
    drawBack();

  } else {
    orbTouchR = 0;
    textPanelH = 0;
    if (view == VIEW_MENU)          drawMenu();
    else if (view == VIEW_SETTINGS) drawSettings();
    else if (view == VIEW_SETUP)    { forgetArmed = false; drawSetup(); }
    else if (view == VIEW_WEATHER) {
      drawTitle("Weather");
      drawBack();
      weatherRequest(false);       // served from cache if still fresh
      weatherDraw(0, 56, lcd.width(), lcd.height() - 56);
    }
    else if (view == VIEW_CLOCK) {
      drawTitle("Clock");
      drawBack();
      clockInvalidate();           // repaint the face and buttons once
      clockRequestTime(false);     // only asks if the RTC needs it
      clockDraw(0, 56, lcd.width(), lcd.height() - 56);
    }
    else if (view == VIEW_SPOTIFY) {
      drawTitle("Music");
      drawBack();
      spotifyEnterView();
    }	
    else {
      drawTitle("Coming soon");
      drawBack();
    }
  }

  Serial.printf("[ui] view %u\n", (unsigned)view);
}

// Greys out when there is nothing to replay, rather than vanishing -
// a control that moves around is harder to hit than one that doesn't.
static void drawControlBar() {
  auto& lcd = boardDisplay();
  bool can = audioCanReplay();

  lcd.fillRect(0, barY, lcd.width(), barH, TFT_BLACK);
  uint16_t edge = can ? lcd.color565(90, 105, 120) : lcd.color565(45, 52, 60);
  uint16_t ink  = can ? lcd.color565(210, 220, 232) : lcd.color565(70, 80, 92);

  lcd.drawRoundRect(repeatX, barY, repeatW, barH, 8, edge);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(ink, TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString("Repeat", repeatX + repeatW / 2, barY + barH / 2);

  // Volume: a track with a filled portion and a knob. Drag anywhere
  // along it; no plus/minus buttons to hunt for.
  int trackY = barY + barH / 2;
  lcd.drawFastHLine(volX, trackY, volW, lcd.color565(60, 70, 82));
  int fill = (volW * volumeLevel) / 255;
  lcd.drawFastHLine(volX, trackY, fill, lcd.color565(0, 190, 255));
  lcd.drawFastHLine(volX, trackY - 1, fill, lcd.color565(0, 190, 255));
  lcd.fillCircle(volX + fill, trackY, 9, lcd.color565(150, 225, 250));
  lcd.fillCircle(volX + fill, trackY, 6, lcd.color565(20, 120, 160));

  lcd.setTextDatum(top_left);
}

static void setVolume(uint8_t v, bool persist) {
  volumeLevel = v;
  boardSetVolume(volumeLevel);
  if (persist) {
    prefs.begin("ui", false);
    prefs.putUChar("volume", volumeLevel);
    prefs.end();
    Serial.printf("[ui] volume %u/255 (%u%%)\n",
                  volumeLevel, (volumeLevel * 100) / 255);
  }
}

// Drawn only while a conversation is active; erased when it ends.
static void drawEndButton() {
  auto& lcd = boardDisplay();
  bool show = conversationModeActive();

  lcd.fillRect(0, 0, END_HIT_W, END_H + 6, TFT_BLACK);
  if (!show) return;

  lcd.drawRoundRect(8, 6, END_W, END_H, 8, lcd.color565(150, 80, 80));
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(230, 150, 150), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString("End", 8 + END_W / 2, 6 + END_H / 2);
  lcd.setTextDatum(top_left);
}

// A ringing timer takes the whole screen. It is the one thing the
// device does that is genuinely time-critical to the person in the
// room, so it should not be a line of text they have to notice.
static void drawTimerAlarm() {
  auto& lcd = boardDisplay();
  lcd.fillScreen(TFT_BLACK);

  int cy = lcd.height() / 2;
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(255, 190, 60), TFT_BLACK);
  lcd.setTextSize(4);
  lcd.drawString("TIMER", lcd.width() / 2, cy - 40);

  if (timerLabel()[0]) {
    lcd.setTextColor(lcd.color565(235, 240, 246), TFT_BLACK);
    lcd.setTextSize(2);
    lcd.drawString(timerLabel(), lcd.width() / 2, cy + 6);
  }

  lcd.setTextColor(lcd.color565(140, 152, 166), TFT_BLACK);
  lcd.setTextSize(1);
  lcd.drawString("touch to dismiss", lcd.width() / 2, cy + 48);
  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}

static void drawMenuButton() {
  auto& lcd = boardDisplay();
  int x = lcd.width() - MENU_W;
  lcd.fillRect(x, 0, MENU_W, MENU_H, TFT_BLACK);
  uint16_t ink = lcd.color565(140, 155, 170);
  int cx = x + MENU_W / 2, cy = MENU_H / 2 + 2;
  for (int i = -1; i <= 1; i++) {
    lcd.drawFastHLine(cx - 10, cy + i * 7, 20, ink);
    lcd.drawFastHLine(cx - 10, cy + i * 7 + 1, 20, ink);
  }
}

static void drawBack() {
  auto& lcd = boardDisplay();
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(150, 165, 180), TFT_BLACK);
  lcd.setTextSize(3);
  lcd.drawString("<", BACK_W / 2, BACK_H / 2 + 4);

  // A faint rule under the whole bar, so it reads as one tappable
  // strip rather than a chevron floating next to a heading.
  lcd.drawFastHLine(0, BACK_HIT_H - 1, lcd.width(), lcd.color565(38, 46, 55));

  lcd.setTextSize(2);
  lcd.setTextDatum(top_left);
}

static void drawTitle(const char* title) {
  auto& lcd = boardDisplay();
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(235, 240, 246), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString(title, lcd.width() / 2, BACK_H / 2 + 4);
  lcd.setTextDatum(top_left);
}

// Two columns of tiles. Ones that aren't built yet are drawn dimmed
// and say so when tapped, rather than being hidden - it's clearer
// that they're coming than that they don't exist.
static void tileRect(uint8_t i, int& x, int& y, int& w, int& h) {
  auto& lcd = boardDisplay();
  const int cols = 2, pad = 10, top = 64;
  w = (lcd.width() - pad * (cols + 1)) / cols;

  // Height derived from what's available rather than fixed, so the
  // grid fits the Core2's 320x240 as well as the handheld's 320x480.
  // A hardcoded 78px pushed the fifth tile off the shorter screen.
  int rows = (TILE_COUNT + cols - 1) / cols;
  int avail = lcd.height() - top - pad;
  h = (avail - pad * (rows - 1)) / rows;
  if (h > 78) h = 78;
  if (h < 44) h = 44;

  int col = i % cols, row = i / cols;
  x = pad + col * (w + pad);
  y = top + row * (h + pad);
}

static void drawMenu() {
  auto& lcd = boardDisplay();
  drawTitle("Widgets");
  drawBack();

  for (uint8_t i = 0; i < TILE_COUNT; i++) {
    int x, y, w, h; tileRect(i, x, y, w, h);
    uint16_t edge = TILES[i].ready ? lcd.color565(90, 105, 120)
                                   : lcd.color565(48, 56, 64);
    uint16_t ink  = TILES[i].ready ? lcd.color565(220, 228, 238)
                                   : lcd.color565(88, 98, 110);
    lcd.drawRoundRect(x, y, w, h, 10, edge);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(ink, TFT_BLACK);
    lcd.setTextSize(2);
    lcd.drawString(TILES[i].label, x + w / 2, y + h / 2 - 6);
    if (!TILES[i].ready) {
      lcd.setTextSize(1);
      lcd.setTextColor(lcd.color565(80, 90, 102), TFT_BLACK);
      lcd.drawString("soon", x + w / 2, y + h / 2 + 16);
      lcd.setTextSize(2);
    }
    lcd.setTextDatum(top_left);
  }
}

static int brightX = 0, brightW = 0, brightY = 0;
// Setup page geometry. These two actions were on the Settings page,
// 14px apart - and one of them wipes the pairing. Giving them a page
// of their own means they can be far enough apart that a mis-tap
// can't cost you a re-registration.
static int setupWifiY = 0, setupForgetY = 0;
static int setupBtnX = 0, setupBtnW = 0;
static const int SETUP_BTN_H = 56;


// Draws just the slider and its readout, clearing that band first.
// Split out from drawSettings() because dragging repaints this many
// times a second: without the clear, every knob position you pass
// through stays on screen as a trail.
static void drawBrightnessSlider() {
  auto& lcd = boardDisplay();

  lcd.fillRect(0, brightY - 20, lcd.width(), 48, TFT_BLACK);

  lcd.drawFastHLine(brightX, brightY, brightW, lcd.color565(60, 70, 82));
  int fill = (brightW * brightness) / 255;
  lcd.drawFastHLine(brightX, brightY, fill, lcd.color565(255, 200, 0));
  lcd.drawFastHLine(brightX, brightY - 1, fill, lcd.color565(255, 200, 0));
  lcd.fillCircle(brightX + fill, brightY, 10, lcd.color565(255, 226, 130));
  lcd.fillCircle(brightX + fill, brightY, 6, lcd.color565(150, 110, 0));

  lcd.setTextSize(1);
  lcd.setTextDatum(top_left);
  lcd.setTextColor(lcd.color565(120, 132, 146), TFT_BLACK);
  char buf[16];
  snprintf(buf, sizeof(buf), "%u%%", (brightness * 100) / 255);
  lcd.drawString(buf, brightX, brightY + 18);
  lcd.setTextSize(2);
}

static void drawSetup() {
  auto& lcd = boardDisplay();
  drawTitle("Setup");
  drawBack();

  setupBtnX = 24;
  setupBtnW = lcd.width() - 48;
  setupWifiY   = 110;
  setupForgetY = 260;      // deliberately far from the one above

  lcd.setTextDatum(top_left);
  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(120, 132, 146), TFT_BLACK);
  char buf[64];
  snprintf(buf, sizeof(buf), "network: %s", provisionSsid());
  lcd.drawString(buf, setupBtnX, 78);
  snprintf(buf, sizeof(buf), "device: %s", boardName());
  lcd.drawString(buf, setupBtnX, 92);

  // ---- change network ----
  lcd.drawRoundRect(setupBtnX, setupWifiY, setupBtnW, SETUP_BTN_H, 10,
                    lcd.color565(70, 100, 130));
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(lcd.color565(150, 190, 230), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString("Change WiFi", lcd.width() / 2, setupWifiY + 24);
  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(100, 118, 136), TFT_BLACK);
  lcd.drawString("keeps this device paired", lcd.width() / 2, setupWifiY + 44);

  // ---- unpair ----
  lcd.fillRect(setupBtnX, setupForgetY, setupBtnW, SETUP_BTN_H, TFT_BLACK);
  lcd.drawRoundRect(setupBtnX, setupForgetY, setupBtnW, SETUP_BTN_H, 10,
                    forgetArmed ? lcd.color565(210, 70, 70)
                                : lcd.color565(120, 60, 60));
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(forgetArmed ? lcd.color565(255, 170, 170)
                               : lcd.color565(210, 130, 130), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString(forgetArmed ? "Tap again to confirm" : "Forget setup",
                 lcd.width() / 2, setupForgetY + 24);
  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(120, 90, 90), TFT_BLACK);
  lcd.drawString("needs a new pairing code", lcd.width() / 2, setupForgetY + 44);

  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}

static void drawSettings() {
  auto& lcd = boardDisplay();
  drawTitle("Settings");
  drawBack();

  brightX = 20;
  brightW = lcd.width() - 40;
  brightY = 120;

  lcd.setTextColor(lcd.color565(190, 200, 212), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.setTextDatum(top_left);
  lcd.drawString("Brightness", brightX, brightY - 46);

  drawBrightnessSlider();

  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(120, 132, 146), TFT_BLACK);
  char buf[64];
  snprintf(buf, sizeof(buf), "%s  |  %s", boardName(), boardRole());
  lcd.drawString(buf, brightX, lcd.height() - 60);

  snprintf(buf, sizeof(buf), "network: %s", provisionSsid());
  lcd.drawString(buf, brightX, lcd.height() - 74);
  int8_t batt = boardBatteryPercent();
  if (batt >= 0) {
    snprintf(buf, sizeof(buf), "battery %d%%%s", batt,
             boardIsCharging() ? " (charging)" : "");
  } else {
    // -1 means no cell fitted or the gauge hasn't settled - saying so
    // beats showing 0%, which reads as a flat battery.
    snprintf(buf, sizeof(buf), "battery %s",
             boardIsCharging() ? "charging (no cell)" : "unknown");
  }
  lcd.drawString(buf, brightX, lcd.height() - 46);

  snprintf(buf, sizeof(buf), "wifi %d dBm   heap %u KB",
           relayWiFiRssi(), (unsigned)(ESP.getFreeHeap() / 1024));
  lcd.drawString(buf, brightX, lcd.height() - 32);

  // Provisioning actions live on the Setup page now - they were too
  // close together here, and one of them wipes the pairing.
  lcd.setTextSize(2);
}

static void setBrightness(uint8_t b, bool persist) {
  brightness = b < 20 ? 20 : b;       // never let it go fully dark
  boardSetBrightness(brightness);
  if (persist) {
    prefs.begin("ui", false);
    prefs.putUChar("bright", brightness);
    prefs.end();
    Serial.printf("[ui] brightness %u/255\n", brightness);
  }
}

static void setView(ViewMode v) {
  if (view == v) return;
  if (view == VIEW_SPOTIFY) spotifyExitView();   // stop polling on the way out
  view = v;
  applyView();
}

static void goToSleep(const char* reason) {
  if (asleep) return;
  asleep = true;
  // Stop the music widget polling: fetching 200KB of artwork for a
  // screen that is off is pure waste, and it keeps the relay awake.
  if (view == VIEW_SPOTIFY) spotifyExitView();
  // End any conversation first - going to sleep mid-turn would leave
  // the mic open with the screen dark.
  if (conversationModeActive() || conversationState() != CONV_IDLE) {
    conversationStop();
  }
  boardDisplaySleep();
  Serial.printf("[sleep] screen off (%s)\n", reason);
}

static void wakeUp() {
  if (!asleep) return;
  asleep = false;
  lastActivityMs = millis();

  boardDisplayWake();
  boardSetBrightness(SCREEN_BRIGHTNESS);

  auto& lcd = boardDisplay();
  lcd.fillScreen(TFT_BLACK);
  applyView();
  if (view == VIEW_SPOTIFY) spotifyEnterView();
  showDetail(relaySessionReady() ? "touch orb to talk" : "connecting");
  Serial.println("[sleep] awake");
}

static void onStateChange(ConvState s) {
  orbSetState(s);
  drawState(STYLES[s]);
  if (!splashActive && !asleep && view == VIEW_HOME) drawEndButton();
  Serial.printf("[ui] %s%s\n", STYLES[s].label,
                conversationModeActive() ? " (conversation)" : "");
}

// ---- relay callbacks ----------------------------------------
static uint32_t deltaCount = 0;

static void onConnected()    { showDetail("relay connected"); }

static void onDisconnected() {
  conversationOnDisconnected();
  drawState(OFFLINE);
  showDetail("relay lost");
}

static void onSessionReady() {
  // Sync the clock as soon as the relay is reachable, rather than
  // waiting for someone to open the widget. A device that is never
  // asked for the time keeps whatever it had.
  clockRequestTime(false);

  if (splashActive) {
    splashActive = false;      // hand the screen over to the UI
    applyView();
  }
  showDetail("touch to talk");
  boardHaptic(1);
}

static void onAudioDelta(const char* b64, size_t len) {
  if (++deltaCount == 1) {
    Serial.printf("[audio] first delta, %u base64 chars\n", (unsigned)len);
  }
  audioQueueBase64(b64, len);
}

static void onTranscript(const char* text, size_t len) {
  Serial.printf("%.*s", (int)len, text);
  transcriptAppend(text, len);
}

static void onResponseCreated() {
  lastActivityMs = millis();
  transcriptNewEntry();
  deltaCount = 0;
  conversationOnResponseCreated();
}

static void onResponseDone(bool hadToolCall) {
  if (!asleep && view == VIEW_HOME) drawControlBar();
  AudioStats st = audioGetStats();
  Serial.printf("\n[stats] %u deltas | buffered %uKB peak %uKB | dropped %u "
                "underruns %u decErr %u | heap %u\n",
                deltaCount,
                (unsigned)(st.buffered / 1024), (unsigned)(st.peakBuffered / 1024),
                st.dropped, st.underruns, st.decodeErrors, ESP.getFreeHeap());
  audioResetStats();
  conversationOnResponseDone(hadToolCall);
}

// Hardware commands from relay tool calls. This callback existed in
// relay.h from the start but was never connected - the timer is the
// first thing to need it.
static void onDeviceCommand(const char* cmd, size_t cmdLen,
                            const char* value, size_t valueLen) {
  Serial.printf("[cmd] %.*s = %.*s\n",
                (int)cmdLen, cmd, (int)valueLen, value);
  lastActivityMs = millis();

  if (cmdLen == 5 && memcmp(cmd, "timer", 5) == 0) {
    char buf[16];
    size_t n = valueLen < sizeof(buf) - 1 ? valueLen : sizeof(buf) - 1;
    memcpy(buf, value, n);
    buf[n] = '\0';
    uint32_t secs = (uint32_t)atol(buf);

    if (asleep && secs > 0) wakeUp();
    timerStart(secs, "");
    return;
  }

  Serial.println("[cmd] unknown - ignored");
}

static void onDeviceData(const char* what, size_t whatLen,
                         const char* payload, size_t len) {
  if (whatLen == 7 && memcmp(what, "weather", 7) == 0) {
    weatherOnData(payload, len);
  } else if (whatLen == 4 && memcmp(what, "time", 4) == 0) {
    clockOnData(payload, len);
  } else {
    Serial.printf("[relay] unhandled data: %.*s\n", (int)whatLen, what);
  }
}

static void onError(const char* payload, size_t len) {
  showDetail("API error - see log");
}

// ---- input --------------------------------------------------
static void onWake() { Serial.println("[input] wake word"); conversationTrigger(); }
static void onWakeEnd() { Serial.println("[input] stop phrase"); conversationStop(); }

// Full-screen setup message, used only before the device is paired.
static void provisionStatusScreen(const char* line1, const char* line2) {
  auto& lcd = boardDisplay();
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextDatum(middle_center);

  lcd.setTextColor(lcd.color565(200, 210, 222), TFT_BLACK);
  lcd.setTextSize(2);
  lcd.drawString(line1, lcd.width() / 2, lcd.height() / 2 - 50);

  if (line2 && line2[0]) {
    // The claim code is the thing being read off the screen and typed
    // into a browser, so it gets the largest type on the device.
    bool isCode = (strlen(line2) == 6);
    lcd.setTextColor(isCode ? lcd.color565(255, 200, 0)
                            : lcd.color565(150, 165, 180), TFT_BLACK);
    lcd.setTextSize(isCode ? 5 : 2);
    lcd.drawString(line2, lcd.width() / 2, lcd.height() / 2 + 10);
  }

  lcd.setTextSize(1);
  lcd.setTextColor(lcd.color565(110, 122, 136), TFT_BLACK);
  if (provisionStatus() == PROV_PORTAL) {
    lcd.drawString("join this wifi network from your phone",
                   lcd.width() / 2, lcd.height() / 2 + 70);
  } else if (provisionStatus() == PROV_CLAIMING) {
    lcd.drawString("enter it on the relay settings page",
                   lcd.width() / 2, lcd.height() / 2 + 70);
  }

  lcd.setTextDatum(top_left);
  lcd.setTextSize(2);
}

void setup() {
  boardInit();

#if AUDIO_ONLY_DIAG
  // Everything below this is skipped: no provisioning, no WiFi,
  // no relay, no conversation layer. Just the audio path, which
  // is what the bench sketch proves works.
  {
    if (!audioBegin(SAMPLE_RATE)) Serial.println("[diag] ring alloc failed");
    boardAudioBegin(SAMPLE_RATE);
    boardSetVolume(200);

    auto& lcd = boardDisplay();
    lcd.fillScreen(TFT_BLACK);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(TFT_YELLOW, TFT_BLACK);
    lcd.setTextSize(2);
    lcd.drawString("AUDIO ONLY", lcd.width() / 2, 90);
    lcd.setTextSize(1);
    lcd.setTextColor(TFT_DARKGREY, TFT_BLACK);
    lcd.drawString("BtnA = tone", lcd.width() / 2, 130);
    lcd.setTextDatum(top_left);

    Serial.println("[diag] audio-only mode - setup ends here");
  }
  return;
#endif

  auto& lcd = boardDisplay();
  lcd.setTextSize(2);
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  lcd.drawString(boardName(), lcd.width() / 2, 30);
  lcd.setTextSize(1);
  lcd.setTextColor(TFT_DARKGREY, TFT_BLACK);
  lcd.drawString(boardCapsString(), lcd.width() / 2, 55);
  lcd.setTextSize(2);
  lcd.setTextDatum(top_left);

  // Provisioning first: without WiFi and a token there is nothing
  // else to do. It only blocks on a device that hasn't been set up.
  provisionBegin(provisionStatusScreen);
  while (provisionStatus() != PROV_READY) {
    provisionLoop();
    delay(10);
  }

  drawSplash("connecting to wifi");

  if (!relayBeginWiFi()) {
    drawSplash("wifi failed - restarting");
    delay(3000);
    ESP.restart();
  }
  drawSplash("reaching the relay");

  // Size the orb from the space ACTUALLY available between the
  // status band and the control bar - not from the narrower screen
  // dimension. On the Core2's 320x240 the old rule gave a 200px orb
  // whose touch circle reached down over the Repeat button and the
  // volume slider.
  {
    int barTop  = lcd.height() - 44 - 6;      // matches barY below
    int vertical = (barTop - 20) - 44;        // 44 = below the status band
    int horizontal = lcd.width() - 40;
    orbSize = vertical < horizontal ? vertical : horizontal;
    if (orbSize < 80) orbSize = 80;
  }
  if (!orbBegin(orbSize)) Serial.println("[orb] alloc failed - continuing");
  transcriptBegin();
  timerBegin();
  weatherBegin();
  clockBegin();
  spotifyBegin();

  if (!audioBegin(SAMPLE_RATE))        { showDetail("AUDIO ALLOC FAILED"); return; }
  if (!conversationBegin(SAMPLE_RATE)) { showDetail("CAPTURE ALLOC FAILED"); return; }

  boardAudioBegin(SAMPLE_RATE);


  prefs.begin("ui", true);
  volumeLevel = prefs.getUChar("volume", 200);
  brightness  = prefs.getUChar("bright", 200);
  prefs.end();
  if (brightness < 30) brightness = 30;     // never boot to a dark screen
  boardSetBrightness(brightness);
  if (volumeLevel < 20) volumeLevel = 20;   // never boot effectively mute
  boardSetVolume(volumeLevel);

  // Streaming again on BOTH boards. The Waveshare needed to wait for
  // a whole response only while it fed I2S from loop(); it now has a
  // dedicated writer task on core 0 like the Core2, so playback is no
  // longer at the mercy of loop() timing and starts as soon as the
  // prebuffer is banked.
  //
  // If choppiness ever returns, audioSetWaitForComplete(true) is the
  // fallback - smooth at the cost of waiting for the reply to finish
  // generating.

  audioOnPlaybackFinished(conversationOnPlaybackFinished);
  conversationOnStateChange(onStateChange);

  RelayHandlers h;
  h.onConnected       = onConnected;
  h.onDisconnected    = onDisconnected;
  h.onSessionReady    = onSessionReady;
  h.onAudioDelta      = onAudioDelta;
  h.onTranscript      = onTranscript;
  h.onResponseCreated = onResponseCreated;
  h.onResponseDone    = onResponseDone;
  h.onSpeechStopped   = conversationOnSpeechStopped;
  h.onDeviceData      = onDeviceData;
  h.onDeviceCommand   = onDeviceCommand;
  h.onError           = onError;
  relayBegin(h);

  // Between socket reads, service playback AND sample touch. Both
  // suffer from the same thing: a burst of frame decryption is long
  // enough to starve the speaker and to miss a quick tap.
  relaySetPump([]() { audioService(); boardPollTouch(); });

  if (boardHasCap(CAP_WAKEWORD)) boardWakeWordBegin(onWake, onWakeEnd);

  Serial.printf("[boot] free heap %u, free psram %u\n",
                ESP.getFreeHeap(), ESP.getFreePsram());
}

void loop() {
  boardUpdate();

#if AUDIO_ONLY_DIAG
  if (boardButtonPressed()) {
    Serial.println("[diag] tone");
    boardTestTone();
  }
  delay(10);
  return;
#endif

  relayLoop();

  // Never let the splash become the whole experience. If the relay
  // doesn't answer, drop into the normal UI anyway - the widgets,
  // volume and settings all work offline, and a device stuck on a
  // logo looks broken rather than disconnected.
  if (splashActive) {
    static uint32_t splashSinceMs = 0;
    if (!splashSinceMs) splashSinceMs = millis();
    if (millis() - splashSinceMs > 12000) {
      Serial.println("[ui] relay not ready - showing the UI anyway");
      splashActive = false;
      applyView();
      showDetail("relay unreachable");
    }
  }

  // ---- ringing timer takes over ----
  {
    static bool alarmShown = false;
    timerLoop();

    if (timerAlarming()) {
      if (asleep) wakeUp();
      if (!alarmShown) { drawTimerAlarm(); alarmShown = true; }

      // ANY touch or button dismisses. A device that will not stop
      // beeping is worse than one that never beeped.
      auto at = boardTouch();
      if (at.justPressed || boardButtonPressed()) {
        timerDismiss();
        alarmShown = false;
        applyView();
      }
      delay(10);
      return;                     // nothing else runs while it rings
    }
    alarmShown = false;
  }

  // ---- wake button: the only way in and out of sleep ----
  if (boardButtonPressed()) {
    if (asleep) wakeUp();
    else goToSleep("button");
  }

  // Audio has the only hard real-time deadline, so service it right
  // after reading the socket and before any UI work.
  audioService();
  conversationLoop();

  // Touch is ignored entirely while asleep - that is the whole point.
  auto t = (asleep && !SWIPE_TO_WAKE) ? BoardTouch{} : boardTouch();

  // ---- swipe-down gesture ----
  {
    static bool tracking = false;
    static int startY = 0, maxY = 0;
    static bool wasPressed = false;

    // Both corner controls are excluded from the gesture strip.
    // Otherwise a tap on End or the menu would be held until release
    // instead of firing at once, and a swipe begun on one of them
    // would be swallowed.
    bool inCorner = (t.x < END_HIT_W) ||
                    (t.x > boardDisplay().width() - MENU_HIT_W);

    if (t.justPressed && t.y < SWIPE_ZONE_H && !inCorner) {
      tracking = true;
      startY = maxY = t.y;
      t.justPressed = false;      // hold the tap until we know what it was
    } else if (tracking && t.pressed) {
      if (t.y > maxY) maxY = t.y;
      t.justPressed = false;
    } else if (tracking && !t.pressed && wasPressed) {
      tracking = false;
      int need = asleep ? SWIPE_WAKE_DY : SWIPE_MIN_DY;
      if (maxY - startY >= need) {
        if (asleep) wakeUp();
        else goToSleep("swipe");
      } else if (asleep) {
        // Too short while asleep: ignore it entirely rather than
        // letting it through as a tap on an invisible screen.
        Serial.printf("[sleep] swipe too short (%d < %d)\n",
                      maxY - startY, need);
      } else {
        // Not a swipe after all - let it through as a tap now.
        t.justPressed = true;
        t.x = boardDisplay().width() / 2;
        t.y = startY;
      }
    }
    wasPressed = t.pressed;
  }

  // Slider drag: tracked on HELD touch, not just the initial press,
  // so it follows the finger. Persisted only on release - writing to
  // flash on every pixel of movement would wear it out and stall the
  // loop mid-drag.
  {
    static bool dragging = false;
    bool inBar = t.pressed && t.y >= barY && t.y <= barY + barH;
    bool inTrack = inBar && t.x >= volX - 12 && t.x <= volX + volW + 12;

    if (inTrack && view == VIEW_HOME) {
      int pos = t.x - volX;
      if (pos < 0) pos = 0;
      if (pos > volW) pos = volW;
      setVolume((uint8_t)((pos * 255) / volW), false);
      drawControlBar();
      dragging = true;
      lastActivityMs = millis();
      t.justPressed = false;      // a drag is not a tap
    } else if (dragging && !t.pressed) {
      dragging = false;
      setVolume(volumeLevel, true);   // commit to flash once
    }
  }

  // Brightness drag, same pattern, only while Settings is showing.
  {
    static bool dragging = false;
    bool inTrack = t.pressed && view == VIEW_SETTINGS &&
                   t.y >= brightY - 22 && t.y <= brightY + 22 &&
                   t.x >= brightX - 12 && t.x <= brightX + brightW + 12;
    if (inTrack) {
      int pos = t.x - brightX;
      if (pos < 0) pos = 0;
      if (pos > brightW) pos = brightW;
      setBrightness((uint8_t)((pos * 255) / brightW), false);
      drawBrightnessSlider();
      dragging = true;
      lastActivityMs = millis();
      t.justPressed = false;
    } else if (dragging && !t.pressed) {
      dragging = false;
      setBrightness(brightness, true);
    }
  }
  if (t.justPressed) {
    lastActivityMs = millis();
    int dx = t.x - orbCentreX, dy = t.y - orbCentreY;
    bool onOrb = (dx * dx + dy * dy) <= (orbTouchR * orbTouchR);
    Serial.printf("[input] touch %d,%d (%s)\n", t.x, t.y,
                  onOrb ? "orb" : "panel");

    // ---- non-home views: back chevron, then view-specific ----
    if (view != VIEW_HOME) {
      // The ENTIRE title bar goes back, not just the chevron. On a
      // screen this size there is nothing else up there to hit, and
      // aiming at a corner one-handed is the fiddliest gesture on
      // the device. The chevron stays as the visual cue for where
      // you are going; the target is the whole strip.
      if (t.y < BACK_HIT_H) {
        setView(view == VIEW_MENU ? VIEW_HOME : VIEW_MENU);

      } else if (view == VIEW_SETUP &&
                 t.x >= setupBtnX && t.x <= setupBtnX + setupBtnW) {

        if (t.y >= setupWifiY && t.y <= setupWifiY + SETUP_BTN_H) {
          Serial.println("[ui] changing wifi - token kept");
          provisionForgetWiFi();

        } else if (t.y >= setupForgetY && t.y <= setupForgetY + SETUP_BTN_H) {
          if (forgetArmed) {
            Serial.println("[ui] forgetting setup - confirmed");
            provisionForget(true);
          } else {
            forgetArmed = true;      // second tap does it
            drawSetup();
          }

        } else if (forgetArmed) {
          forgetArmed = false;       // tapping elsewhere disarms
          drawSetup();
        }

      } else if (view == VIEW_CLOCK) {
        if (clockHandleTouch(t.x, t.y)) {
          auto& lcd = boardDisplay();
          clockDraw(0, 56, lcd.width(), lcd.height() - 56);
        }

      } else if (view == VIEW_MENU) {
        for (uint8_t i = 0; i < TILE_COUNT; i++) {
          int tx, ty, tw, th; tileRect(i, tx, ty, tw, th);
          if (t.x >= tx && t.x <= tx + tw && t.y >= ty && t.y <= ty + th) {
            if (TILES[i].ready) setView(TILES[i].target);
            else Serial.printf("[ui] %s not built yet\n", TILES[i].label);
            break;
          }
        }
      }
      // Settings drag is handled in the slider block above.

    } else {
      bool onMenuBtn = (t.y < MENU_HIT_H &&
                        t.x > boardDisplay().width() - MENU_HIT_W);
      bool inBar    = (t.y >= barY && t.y <= barY + barH);
      bool onRepeat = inBar && t.x >= repeatX && t.x <= repeatX + repeatW;
      bool onSlider = inBar && !onRepeat;

      bool onEndBtn = conversationModeActive() &&
                      t.y < END_HIT_H && t.x < END_HIT_W;

      if (onEndBtn) {
        Serial.println("[input] end conversation");
        conversationStop();
        drawEndButton();

      } else if (onMenuBtn) {
        setView(VIEW_MENU);

      } else if (onRepeat) {
        if (conversationState() == CONV_SPEAKING) {
          Serial.println("[input] already speaking - ignoring repeat");
        } else if (audioReplayLast()) {
          conversationOnResponseCreated();
        } else {
          showDetail("nothing to repeat");
        }

      } else if (onSlider) {
        // handled by the drag block above

      } else {
        // Everything else on the home screen talks. The orb circle is
        // generous on purpose - this is the gesture used constantly,
        // and a near miss should still work.
        (void)onOrb;

        // What a tap means depends on WHAT IS HAPPENING, not merely
        // on whether a conversation is running:
        //
        //   listening -> end this turn and send it. Testing only
        //                conversationModeActive() here meant a tap
        //                called conversationStop(), which DISCARDS
        //                the turn - so it went straight back to idle
        //                with nothing sent.
        //   speaking  -> interrupt, and end the conversation
        //   idle      -> start talking
        if (conversationState() == CONV_LISTENING) {
          conversationTrigger();          // commits and asks for a reply
        } else if (conversationModeActive()) {
          conversationStop();
        } else {
          conversationTrigger();
        }
      }
    }
  }

  // Feed the orb whichever signal is live, then render.
  ConvState cs = conversationState();
  if (cs == CONV_SPEAKING)      orbSetLevel(audioLevel());
  else if (cs == CONV_LISTENING) orbSetLevel(conversationMicLevel());
  // The orb only belongs on the home screen and as the transcript's
  // status badge. Other views own the whole display, so rendering it
  // there paints straight over the menu or settings.
  if (!asleep && (view == VIEW_HOME || view == VIEW_TRANSCRIPT)) {
    orbRender();
    if (view == VIEW_TRANSCRIPT && transcriptDirty()) {
      transcriptRender(0, textPanelY, boardDisplay().width(), textPanelH);
    }
  }

  // Weather arrives asynchronously, so repaint when it lands.
  if (!asleep && view == VIEW_WEATHER && weatherDirty()) {
    auto& lcd = boardDisplay();
    weatherDraw(0, 56, lcd.width(), lcd.height() - 56);
  }

  // The clock ticks on its own - a second hand and a running
  // stopwatch both need repainting without any input.
  if (!asleep && view == VIEW_CLOCK && clockNeedsRedraw()) {
    auto& lcd = boardDisplay();
    clockDraw(0, 56, lcd.width(), lcd.height() - 56);
  }

  // The music widget paints from here, not from applyView(): artwork and
  // metadata land asynchronously on the fetch task, and the progress bar
  // has to keep moving between polls. This call also drives the poll
  // timer, so without it the view fetches once and never updates.
  if (!asleep && view == VIEW_SPOTIFY) spotifyTick();

  // Let the LED bar follow the real signal in either direction
  ConvState s = conversationState();
  if (s == CONV_SPEAKING) {
    boardSetLeds(STYLES[s].r, STYLES[s].g, STYLES[s].b,
                 0.25f + audioLevel() * 0.75f);
  } else if (s == CONV_LISTENING) {
    boardSetLeds(STYLES[s].r, STYLES[s].g, STYLES[s].b,
                 0.25f + conversationMicLevel() * 0.75f);
  }

  // Auto-sleep when idle. Never mid-turn: the device would go dark
  // while still listening or talking.
  if (!asleep && conversationState() == CONV_IDLE && !conversationModeActive() &&
      view != VIEW_CLOCK &&        // a timer you can't see isn't much use
      !timerActive() &&
      (millis() - lastActivityMs > AUTO_SLEEP_MS)) {
    goToSleep("idle timeout");
  }

  // Countdown in the hint line, once a second, home view only -
  // enough to reassure without taking space from the orb.
  if (!asleep && view == VIEW_HOME && timerActive()) {
    static uint32_t lastTimerDrawMs = 0;
    if (millis() - lastTimerDrawMs > 1000) {
      lastTimerDrawMs = millis();
      char buf[24], t[8];
      timerFormat(t, sizeof(t));
      snprintf(buf, sizeof(buf), "timer %s", t);
      showDetail(buf);
    }
  }

  static uint32_t lastBattMs = 0;
  if (millis() - lastBattMs > 30000) {
    lastBattMs = millis();
    int8_t b = boardBatteryPercent();
    if (b >= 0) {
      Serial.printf("[status] battery %d%%%s | rssi %d | heap %u\n",
                    b, boardIsCharging() ? " (charging)" : "",
                    relayWiFiRssi(), ESP.getFreeHeap());
    }
  }

  boardLedsUpdate();
}
