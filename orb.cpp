// ============================================================
//  orb.cpp - procedural orb rendering
// ============================================================

#include "orb.h"
#include "board.h"
#include "audio.h"

// lgfx::LGFX_Sprite, NOT M5Canvas. M5Canvas is M5GFX's subclass of
// it and does not exist in the standalone LovyanGFX build the
// handheld uses - so it compiles on the Core2 and fails on the S3.
// The lgfx name works on both.
static lgfx::LGFX_Sprite* sprite = nullptr;
static int spriteSize = 0;
static int maxRadius = 0;
static int centreX = 0, centreY = 0;
static float scale = 1.0f;

static ConvState state = CONV_IDLE;
static float level = 0.0f;        // smoothed
static float target = 0.0f;       // raw, fed in
static uint32_t lastDrawMs = 0;
static bool dirty = true;

// ~20fps idle, slower while speaking. Pushing a large sprite is
// several milliseconds of SPI, and audio has the real deadline.
static const uint16_t FRAME_MS = 50;
static const uint16_t FRAME_MS_SPEAKING = 70;

// Expanding rings fired on loud peaks. -1 = slot free.
static const uint8_t RIPPLE_COUNT = 3;
static float ripple[RIPPLE_COUNT] = {-1.0f, -1.0f, -1.0f};
static float lastRippleLevel = 0.0f;

static void spawnRipple() {
  for (uint8_t i = 0; i < RIPPLE_COUNT; i++) {
    if (ripple[i] < 0.0f) { ripple[i] = 0.0f; return; }
  }
}

bool orbBegin(int size) {
  spriteSize = size;
  maxRadius = (size / 2) - 4;

  sprite = new lgfx::LGFX_Sprite(&boardDisplay());
  sprite->setPsram(true);
  sprite->setColorDepth(16);
  if (!sprite->createSprite(size, size)) {
    Serial.printf("[orb] sprite alloc failed (%dx%d)\n", size, size);
    delete sprite;
    sprite = nullptr;
    return false;
  }

  centreX = boardDisplay().width() / 2;
  centreY = boardDisplay().height() / 2;
  Serial.printf("[orb] %dx%d sprite (%uKB), max radius %d\n",
                size, size, (unsigned)(size * size * 2 / 1024), maxRadius);
  return true;
}

bool orbReady() { return sprite != nullptr; }

void orbSetState(ConvState s) {
  if (state == s) return;
  state = s;
  if (s != CONV_SPEAKING) target = 0.0f;
  dirty = true;
}

void orbSetLevel(float l) {
  if (l > target) target = l;      // fast attack, decayed in render
}

void orbSetPosition(int x, int y) {
  if (x == centreX && y == centreY) return;
  centreX = x; centreY = y;
  dirty = true;
}

void orbSetScale(float s) {
  if (fabsf(s - scale) < 0.001f) return;
  scale = s;
  dirty = true;
}

void orbInvalidate() { dirty = true; }

// Blend two RGB colours, t in 0..1
static uint16_t blend565(uint8_t r1, uint8_t g1, uint8_t b1,
                         uint8_t r2, uint8_t g2, uint8_t b2, float t) {
  if (t < 0) t = 0;
  if (t > 1) t = 1;
  return boardDisplay().color565((uint8_t)(r1 + (r2 - r1) * t),
                                 (uint8_t)(g1 + (g2 - g1) * t),
                                 (uint8_t)(b1 + (b2 - b1) * t));
}

void orbRender() {
  if (!sprite) return;

  // Audio wins. If the playback buffer is running low, skip this
  // frame rather than risk a gap in the speech.
  if (state == CONV_SPEAKING && audioBuffered() > 0 &&
      audioBuffered() < 24000) return;

  uint16_t frameMs = (state == CONV_SPEAKING) ? FRAME_MS_SPEAKING : FRAME_MS;
  if (!dirty && (millis() - lastDrawMs < frameMs)) return;
  lastDrawMs = millis();
  dirty = false;

  float t = millis() / 1000.0f;

  float want;
  uint8_t cr, cg, cb;    // core colour
  uint8_t gr, gg, gb;    // outer glow

  switch (state) {
    case CONV_LISTENING:
      // Driven by the mic, with a floor so it still breathes when
      // you pause.
      want = 0.34f + target * 0.62f + 0.06f * sinf(t * 3.4f);
      cr = 190; cg = 255; cb = 205;
      gr = 0;   gg = 150; gb = 70;
      target *= 0.82f;
      break;

    case CONV_THINKING:
      // Two detuned sines: unsettled rather than a clean pulse.
      want = 0.42f + 0.16f * sinf(t * 7.5f) + 0.08f * sinf(t * 11.3f);
      cr = 255; cg = 225; cb = 130;
      gr = 165; gg = 90;  gb = 0;
      break;

    case CONV_SPEAKING:
      want = 0.34f + target * 0.66f;
      cr = 205; cg = 245; cb = 255;
      gr = 0;   gg = 120; gb = 200;
      // Fire a ring on syllable onsets
      if (target > 0.55f && target > lastRippleLevel + 0.18f) spawnRipple();
      lastRippleLevel = target;
      target *= 0.82f;
      break;

    case CONV_IDLE:
    default:
      want = 0.20f + 0.10f * sinf(t * 1.5f);
      cr = 255; cg = 200; cb = 0;      // warm yellow at rest
      gr = 58;  gg = 100; gb = 100;
      break;
  }

  level += (want - level) * 0.35f;
  if (level < 0) level = 0;
  if (level > 1) level = 1;

  const int c = spriteSize / 2;
  sprite->fillSprite(TFT_BLACK);

  float wobble = 1.0f + 0.035f * sinf(t * 5.1f);
  int rOuter = (int)(maxRadius * scale * (0.40f + 0.60f * level) * wobble);
  int rCap = (int)(maxRadius * scale);
  if (rOuter > rCap) rOuter = rCap;

  // Rings behind the body, so they read as emanating from it
  for (uint8_t i = 0; i < RIPPLE_COUNT; i++) {
    if (ripple[i] < 0.0f) continue;
    ripple[i] += 0.055f;
    if (ripple[i] >= 1.0f) { ripple[i] = -1.0f; continue; }

    float prog = ripple[i];
    int rr = (int)(rOuter + (rCap - rOuter + 26) * prog);
    if (rr >= c) continue;

    float fade = (1.0f - prog) * (1.0f - prog) * 0.85f;
    uint16_t col = boardDisplay().color565(
        (uint8_t)(gr * fade + cr * fade * 0.35f),
        (uint8_t)(gg * fade + cg * fade * 0.35f),
        (uint8_t)(gb * fade + cb * fade * 0.35f));
    sprite->drawCircle(c, c, rr, col);
    sprite->drawCircle(c, c, rr - 1, col);
  }

  // Body: concentric shells, brightness biased toward the core
  const int SHELLS = 16;
  for (int i = SHELLS; i >= 1; i--) {
    float f = (float)i / SHELLS;
    int r = (int)(rOuter * f);
    if (r < 1) continue;
    float mix = 1.0f - f;
    mix = mix * mix;
    float bright = 0.20f + 0.80f * level;
    sprite->fillCircle(c, c, r,
        blend565((uint8_t)(gr * bright), (uint8_t)(gg * bright),
                 (uint8_t)(gb * bright),
                 (uint8_t)(cr * bright), (uint8_t)(cg * bright),
                 (uint8_t)(cb * bright), mix));
  }

  // Hot core, blown out at high levels
  int rCore = (int)(rOuter * 0.26f);
  if (rCore > 0) {
    sprite->fillCircle(c - rCore / 4, c - rCore / 4, rCore,
                       blend565(cr, cg, cb, 255, 255, 255,
                                0.40f + 0.55f * level));
    int rHot = (int)(rCore * 0.45f);
    if (rHot > 0 && level > 0.45f) {
      sprite->fillCircle(c - rCore / 3, c - rCore / 3, rHot,
                         boardDisplay().color565(255, 255, 255));
    }
  }

  sprite->pushSprite(centreX - c, centreY - c);
}
