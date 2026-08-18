// ============================================================
//  board_core2.cpp - M5Stack Core2 (table-top, voice activated)
// ============================================================
//  Wraps M5Unified, FastLED and the M5Unit-ASR module behind
//  board.h. Nothing in here is referenced by shared code.
// ============================================================

#ifdef BOARD_CORE2      // <- without this guard the file would also
                        //    compile into the Waveshare build and fail

#include "board.h"
#include <M5Unified.h>
#include <FastLED.h>
#include <unit_asr.hpp>
#include <Preferences.h>
#include "soc/io_mux_reg.h"   // register defs only - NOT a driver

// ---- LED bar (M5GO Bottom2): 10 x SK6812 on GPIO 25 ----
static const int  LED_PIN   = 25;
static const int  LED_COUNT = 10;
static CRGB leds[LED_COUNT];
static bool ledsReady = false;

// ---- ASR module ----
//  UART pins for the Core2 M-Bus. Verify against the DIP switches.
static const int ASR_RX_PIN = 13;
static const int ASR_TX_PIN = 14;

// ------------------------------------------------------------
//  Wake phrases
// ------------------------------------------------------------
//  These ids are assigned when the ASR firmware is generated, so
//  they must match whatever was flashed to the MODULE - they are
//  not something this sketch can choose.
//
//  To find an id: say the phrase and watch the serial log. The
//  library prints the raw frame as
//      Received data: 0xAA 0x55 <id> 0x55 0xAA
//  and the middle byte is the id.
//
//  Set ASR_END_ID to 0 to leave the end phrase unregistered.
// ------------------------------------------------------------
static const uint8_t ASR_WAKE_ID = 0x46;    // "Hi Max"
static const char*   ASR_WAKE_PHRASE = "Hi Max";

static const uint8_t ASR_END_ID = 0x49;     // "Goodbye Max"
static const char*   ASR_END_PHRASE = "Goodbye Max";
static ASRUnit asr;
static bool asrReady = false;
static BoardWakeHandler wakeHandler = nullptr;
static BoardWakeHandler endHandler = nullptr;

// ============================================================
//  Module Audio (ES8388) - optional output path
// ============================================================
//  Routes playback out through the module's headphone jack to a
//  powered speaker, instead of the Core2's small internal one.
//  Detected at boot, so one firmware image works either way.
//
//  Three things that are easy to get wrong here, all learned the
//  hard way on the bench:
//
//   1. NEVER include <driver/i2s.h>. It links ESP-IDF's legacy
//      I2S driver, which conflicts with the newer one M5Unified
//      uses - the runtime check aborts inside M5.begin() and the
//      device dies before drawing anything. Everything below goes
//      through M5.Speaker, which already owns the peripheral.
//
//   2. Codec registers go over M5.In_I2C, never Arduino Wire.
//      Wire.begin() on pins 21/22 breaks the FT6336 touch
//      controller, and on this board the buttons ARE touch.
//
//   3. The ES8388 needs MCLK and M5's speaker config has no pin
//      for one. Routing I2S0's clock to GPIO0 via CLK_OUT1 is
//      what makes the difference between "everything reports
//      fine and there is no sound" and working audio.
//
//  GPIO0 is shared with the internal PDM microphone's clock, so
//  the routing has to be re-applied every time we switch back to
//  playback.
// ============================================================
// Set false to ignore the module entirely and use the Core2's
// internal speaker - worth knowing about, because a fault in this
// path takes the microphone with it and the whole device goes
// quiet.
//
// Proven on the bench at both 44.1kHz and 24kHz.
static const bool USE_MODULE_AUDIO = true;

static const uint8_t ES8388_ADDR = 0x10;
static const int MODAUDIO_BCK  = 19;
static const int MODAUDIO_WS   = 27;
static const int MODAUDIO_DOUT = 2;

static bool moduleAudio = false;      // set at boot if the codec answers
static uint8_t codecVolume = 0x1B;    // 0x00..0x21

// Digital gain applied BEFORE the codec, via M5Unified.
//
// 16 is unity. The ES8388's headphone outputs are built to drive
// 16-32 ohm headphones, so a speaker - which is a much harder
// load - sounds quiet even at full analogue volume. Raising this
// multiplies the samples themselves, which buys loudness at the
// cost of headroom: too high and speech clips and distorts before
// it gets louder.
//
// 24 is a cautious step up. Try 32 if it is still too quiet, but
// listen for harshness on loud syllables - that is clipping, and
// the real fix then is an amplifier rather than more gain.
static const uint8_t MODULE_MAGNIFICATION = 24;

static bool esWrite(uint8_t reg, uint8_t val) {
  return M5.In_I2C.writeRegister8(ES8388_ADDR, reg, val, 100000);
}
static uint8_t esRead(uint8_t reg) {
  return M5.In_I2C.readRegister8(ES8388_ADDR, reg, 100000);
}

// Playback path only. The ADC is left powered down: it needs
// GPIO34, which the M5GO Bottom2's always-on microphone drives,
// and that conflict has no software fix. Capture stays on the
// Core2's internal mic.
static bool codecInit() {
  bool ok = true;
  ok &= esWrite(0x00, 0x80); delay(20);
  ok &= esWrite(0x00, 0x00);
  ok &= esWrite(0x01, 0x58);
  ok &= esWrite(0x02, 0xF3);
  ok &= esWrite(0x08, 0x00);          // slave mode
  ok &= esWrite(0x03, 0xFF);          // ADC off
  ok &= esWrite(0x04, 0x3C);          // DAC power, outputs on
  ok &= esWrite(0x00, 0x05);
  ok &= esWrite(0x01, 0x40);
  ok &= esWrite(0x17, 0x18);          // I2S, 16 bit
  ok &= esWrite(0x18, 0x02);          // MCLK/LRCK = 256
  ok &= esWrite(0x1A, 0x00);
  ok &= esWrite(0x1B, 0x00);
  ok &= esWrite(0x26, 0x00);
  ok &= esWrite(0x27, 0xB8);
  ok &= esWrite(0x2A, 0xB8);
  ok &= esWrite(0x2E, codecVolume);
  ok &= esWrite(0x2F, codecVolume);
  ok &= esWrite(0x02, 0x00);          // power up
  return ok && (esRead(0x2E) == codecVolume);
}

// Must run after every M5.Speaker.begin(): switching to the mic
// hands GPIO0 back to the PDM clock, so the master clock has to
// be re-established each time playback resumes.
static void routeMclk() {
  REG_WRITE(PIN_CTRL, 0xFFFFFFF0);
  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO0_U, FUNC_GPIO0_CLK_OUT1);
}

// The counterpart, and it matters as much as the routing itself.
//
// PIN_FUNC_SELECT sets the IO MUX function for GPIO0. The internal
// PDM microphone drives its clock on the same pin through the GPIO
// matrix, which the IO MUX selection overrides - so once MCLK is
// routed, the mic gets no clock and hears nothing at all. Handing
// the pin back before M5.Mic.begin() is what keeps capture working.
static void releaseMclk() {
  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO0_U, PIN_FUNC_GPIO);
}

// ---- touch edge detection ----
static bool lastTouchDown = false;
static BoardTouch currentTouch;

// ============================================================
//  Identity
// ============================================================
const char* boardName() { return BOARD_NAME; }
const char* boardRole() { return BOARD_ROLE; }

uint16_t boardCaps() {
  return CAP_SCREEN | CAP_TOUCH | CAP_AUDIO_IN | CAP_AUDIO_OUT |
         CAP_LEDS | CAP_HAPTICS | CAP_BATTERY | CAP_WAKEWORD | CAP_RTC;
  // Note: NOT CAP_FULLDUPLEX - mic and speaker share I2S here.
}

bool boardHasCap(BoardCap cap) { return (boardCaps() & cap) != 0; }

String boardCapsString() {
  String s;
  uint16_t c = boardCaps();
  if (c & CAP_SCREEN)     s += "screen,";
  if (c & CAP_TOUCH)      s += "touch,";
  if (c & CAP_AUDIO_IN)   s += "mic,";
  if (c & CAP_AUDIO_OUT)  s += "speaker,";
  if (c & CAP_LEDS)       s += "leds,";
  if (c & CAP_HAPTICS)    s += "haptics,";
  if (c & CAP_BATTERY)    s += "battery,";
  if (c & CAP_WAKEWORD)   s += "wakeword,";
  if (c & CAP_FULLDUPLEX) s += "fullduplex,";
  if (c & CAP_RTC)        s += "rtc,";
  if (moduleAudio)        s += "lineout,";
  if (s.endsWith(",")) s.remove(s.length() - 1);
  return s;
}

// ============================================================
//  Lifecycle
// ============================================================
void boardInit() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  delay(200);

#if !AUDIO_ONLY_DIAG
  FastLED.addLeds<SK6812, LED_PIN, GRB>(leds, LED_COUNT);
  FastLED.setBrightness(60);
  FastLED.clear(true);
  ledsReady = true;
#else
  Serial.println("[diag] LED bar skipped");
#endif

  Serial.printf("[board] %s (%s) caps=%s\n",
                boardName(), boardRole(), boardCapsString().c_str());
}

void boardUpdate() {
  M5.update();
  if (asrReady) asr.update();

  auto t = M5.Touch.getDetail();
  currentTouch.x = t.x;
  currentTouch.y = t.y;
  currentTouch.pressed = t.isPressed();
  currentTouch.justPressed = t.isPressed() && !lastTouchDown;
  lastTouchDown = t.isPressed();
}

// ============================================================
//  Display - M5GFX derives from LGFX_Device, so shared drawing
//  code works against it unchanged.
// ============================================================
lgfx::LGFX_Device& boardDisplay() { return M5.Display; }
void boardSetBrightness(uint8_t level) { M5.Display.setBrightness(level); }
void boardDisplaySleep() { M5.Display.setBrightness(0); M5.Display.sleep(); }
void boardDisplayWake()  { M5.Display.wakeup(); }

BoardTouch boardTouch() { return currentTouch; }

// No-op: M5Unified samples touch inside M5.update(), and calling
// that repeatedly would break its own button edge detection.
void boardPollTouch() {}

// ============================================================
//  Audio - HALF DUPLEX. Starting one side implicitly ends the
//  other; M5Unified enforces it, and boardIsFullDuplex() tells
//  shared code it must switch rather than overlap.
// ============================================================
bool boardIsFullDuplex() { return false; }

bool boardAudioBegin(uint32_t sampleRate) {
  // Stop both first. M5.begin() has already started the speaker on
  // the internal amplifier's pins, and calling config() + begin()
  // on an already-running speaker does NOT re-apply the pin
  // configuration - it carries on driving the internal amp and the
  // module never sees any data. The bench sketch did this and
  // worked; the first integration did not and was silent.
  M5.Speaker.end();
  M5.Mic.end();

  auto mic = M5.Mic.config();
  mic.sample_rate = sampleRate;
  mic.stereo = false;
  M5.Mic.config(mic);

  // Is a Module Audio fitted? One firmware, either arrangement.
  // ---- narrated, because guessing at this has not worked ----
  uint8_t probe = esRead(0x00);
  bool init = (USE_MODULE_AUDIO && probe != 0xFF) ? codecInit() : false;
  moduleAudio = USE_MODULE_AUDIO && (probe != 0xFF) && init;
  if (USE_MODULE_AUDIO && probe != 0xFF && !init) {
    Serial.println("[audio] codec present but init FAILED");
  }
  if (!USE_MODULE_AUDIO) {
    Serial.println("[board] Module Audio support disabled "
                   "(USE_MODULE_AUDIO = false) - internal speaker");
  } else {
    Serial.printf("[board] Module Audio %s\n",
                  moduleAudio ? "detected - output via jack"
                              : "not fitted - internal speaker");
  }

  auto spk = M5.Speaker.config();
  spk.sample_rate = sampleRate;

  // DO NOT pin i2s_port here.
  //
  // I forced this to I2S_NUM_0 on the theory that CLK_OUT1 emits
  // I2S0's clock and the two had to match. The bench sketch
  // disproves it: it leaves the port at M5's default of 1, routes
  // MCLK exactly the same way, and produces a tone. Setting it to
  // 0 was reasoning rather than evidence, and it is the one thing
  // this integration did that the working sketch did not.

  if (moduleAudio) {
    // Point M5Unified's speaker at the module instead of the
    // internal amplifier. Stereo because the ES8388 expects both
    // slots filled; the audio layer above is mono and duplicates.
    spk.pin_bck      = MODAUDIO_BCK;
    spk.pin_ws       = MODAUDIO_WS;
    spk.pin_data_out = MODAUDIO_DOUT;
    spk.stereo       = true;
  } else {
    spk.stereo = false;
  }

  // DMA and task tuning: applied ONLY to the internal speaker.
  //
  // These values were chosen for the internal amplifier, where
  // shallow buffers caused dropouts on continuous speech. The
  // bench sketch that drove this codec successfully used M5's
  // DEFAULTS throughout, and that is now the only untested
  // difference left between it and this integration - so the
  // module path gets the defaults it was proven with.
  //
  // If the module works and later stutters, reintroduce these one
  // at a time rather than all four together.
  if (!moduleAudio) {
    spk.dma_buf_len   = 512;
    spk.dma_buf_count = 16;
    spk.task_priority    = 8;
    spk.task_pinned_core = 0;    // loop() runs on core 1
  } else {
    spk.magnification = MODULE_MAGNIFICATION;
  }
  M5.Speaker.config(spk);

  bool spkOk = M5.Speaker.begin();
  Serial.printf("[audio] Speaker.begin %s | pins bck %d ws %d dout %d | "
                "rate %u | stereo %d | dma %u x %u | mag %u\n",
                spkOk ? "ok" : "FAILED",
                spk.pin_bck, spk.pin_ws, spk.pin_data_out,
                (unsigned)spk.sample_rate, (int)spk.stereo,
                (unsigned)spk.dma_buf_count, (unsigned)spk.dma_buf_len,
                (unsigned)spk.magnification);

  if (moduleAudio) {
    routeMclk();
    Serial.println("[audio] MCLK routed to GPIO0");
    // Short chirp at boot: says the output path is alive without
    // waiting for a reply to find out.
    M5.Speaker.setVolume(200);
    M5.Speaker.tone(880.0f, 120);
    delay(300);
  }
  return true;
}

bool boardMicBegin() {
  M5.Speaker.end();
  // Give GPIO0 back to the microphone's clock before starting it.
  if (moduleAudio) releaseMclk();
  return M5.Mic.begin();
}
void boardMicEnd()   { M5.Mic.end(); }

bool boardMicRead(int16_t* buffer, size_t samples) {
  if (!M5.Mic.isEnabled()) return false;
  return M5.Mic.record(buffer, samples);
}

bool boardSpeakerBegin() {
  M5.Mic.end();
  bool ok = M5.Speaker.begin();
  // The mic's PDM clock took GPIO0 back; the codec needs it as
  // MCLK again or playback resumes silently.
  if (ok && moduleAudio) routeMclk();
  return ok;
}
void boardSpeakerEnd()   { M5.Speaker.end(); }

bool boardSpeakerPlay(const int16_t* samples, size_t count, uint32_t rate) {
  // stop_current_sound MUST stay false or each block cuts off the last.
  // Also note playRaw does NOT copy - the caller's buffer must outlive
  // playback, which is why the shared PCM ring is large.
  return M5.Speaker.playRaw(samples, count, rate, false, 1, 0, false);
}

uint8_t boardSpeakerQueued() { return M5.Speaker.isPlaying(0); }
void boardSpeakerStop()      { M5.Speaker.stop(); }
void boardSetVolume(uint8_t v) {
  if (moduleAudio) {
    // The codec's analogue output volume has a far more usable
    // range than the digital gain, and leaves headroom rather
    // than clipping at the top.
    M5.Speaker.setVolume(200);
    codecVolume = (uint8_t)((uint32_t)v * 0x21 / 255);
    esWrite(0x2E, codecVolume);
    esWrite(0x2F, codecVolume);
  } else {
    M5.Speaker.setVolume(v);
  }
}

// ============================================================
//  Haptics, LEDs, battery
// ============================================================
static uint8_t  buzzLeft = 0;
static bool     buzzOn = false;
static uint32_t buzzNextMs = 0;

void boardHaptic(uint8_t pulses) { buzzLeft = pulses; buzzOn = false; buzzNextMs = 0; }

// Driven from boardLedsUpdate() so nothing here ever calls delay() -
// blocking the loop starves the audio feed.
static void serviceBuzz() {
  if (buzzLeft == 0 && !buzzOn) return;
  if (millis() < buzzNextMs) return;
  if (buzzOn) {
    M5.Power.setVibration(0);
    buzzOn = false;
    if (buzzLeft > 0) buzzNextMs = millis() + 65;
  } else if (buzzLeft > 0) {
    M5.Power.setVibration(110);
    buzzOn = true;
    buzzLeft--;
    buzzNextMs = millis() + 55;
  }
}

void boardSetLeds(uint8_t r, uint8_t g, uint8_t b, float level) {
  if (!ledsReady) return;
  const int perSide = LED_COUNT / 2;
  float lit = level * perSide;
  for (int i = 0; i < perSide; i++) {
    float amount = constrain(lit - i, 0.0f, 1.0f);
    CRGB c = CRGB(r, g, b);
    c.nscale8_video((uint8_t)(amount * 255));
    leds[i] = c;
    leds[LED_COUNT - 1 - i] = c;    // mirror the far side
  }
}

void boardLedsUpdate() {
  serviceBuzz();
  if (ledsReady) FastLED.show();
}

bool boardButtonPressed() { return M5.BtnA.wasPressed(); }

void boardTestTone() { M5.Speaker.tone(440.0f, 500); }

void boardBeep(uint16_t freqHz, uint16_t ms) {
  M5.Speaker.tone((float)freqHz, ms);
}

bool boardRtcRead(struct tm& out) {
  if (!M5.Rtc.isEnabled()) return false;
  auto dt = M5.Rtc.getDateTime();
  out.tm_sec  = dt.time.seconds;
  out.tm_min  = dt.time.minutes;
  out.tm_hour = dt.time.hours;
  out.tm_mday = dt.date.date;
  out.tm_wday = dt.date.weekDay;
  out.tm_mon  = dt.date.month - 1;
  out.tm_year = dt.date.year - 1900;
  return true;
}

bool boardRtcWrite(const struct tm& in) {
  if (!M5.Rtc.isEnabled()) return false;
  m5::rtc_datetime_t dt;
  dt.time.seconds = in.tm_sec;
  dt.time.minutes = in.tm_min;
  dt.time.hours   = in.tm_hour;
  dt.date.date    = in.tm_mday;
  dt.date.weekDay = in.tm_wday;
  dt.date.month   = in.tm_mon + 1;
  dt.date.year    = in.tm_year + 1900;
  M5.Rtc.setDateTime(dt);
  return true;
}

int8_t boardBatteryPercent() { return (int8_t)M5.Power.getBatteryLevel(); }
bool   boardIsCharging()     { return M5.Power.isCharging(); }

// ============================================================
//  Wake word - handled entirely by the ASR co-processor
// ============================================================
static void asrWakeTrampoline() { if (wakeHandler) wakeHandler(); }
static void asrEndTrampoline()  { if (endHandler) endHandler(); }

void boardWakeWordBegin(BoardWakeHandler onWake, BoardWakeHandler onEnd) {
  wakeHandler = onWake;
  endHandler = onEnd;

#if AUDIO_ONLY_DIAG
  Serial.println("[diag] ASR module skipped");
  return;
#endif

  asr.begin(&Serial1, 115200, ASR_RX_PIN, ASR_TX_PIN);
  asr.addCommandWord(ASR_WAKE_ID, ASR_WAKE_PHRASE, asrWakeTrampoline);

  if (ASR_END_ID != 0) {
    asr.addCommandWord(ASR_END_ID, ASR_END_PHRASE, asrEndTrampoline);
    Serial.printf("[board] ASR ready - wake \"%s\" (0x%02X), "
                  "end \"%s\" (0x%02X)\n",
                  ASR_WAKE_PHRASE, ASR_WAKE_ID, ASR_END_PHRASE, ASR_END_ID);
  } else {
    Serial.printf("[board] ASR ready - wake \"%s\" (0x%02X). No end phrase: "
                  "set ASR_END_ID to the id of \"%s\"\n",
                  ASR_WAKE_PHRASE, ASR_WAKE_ID, ASR_END_PHRASE);
  }
  asrReady = true;
}

#endif // BOARD_CORE2
