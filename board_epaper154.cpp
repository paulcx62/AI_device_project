// ============================================================
//  board_epaper154.cpp - Waveshare ESP32-S3-Touch-ePaper-1.54 (V2)
// ============================================================
//  Third body in the Max ecosystem. Same ES8311 codec as the
//  Waveshare S3 handheld, so the audio path here is that file's
//  implementation with three differences:
//
//    1. Different I2S pins (see PIN_ constants below).
//    2. No TCA9554 expander. The amplifier enable is a direct
//       GPIO, and so are the three power rails.
//    3. Power rails must be asserted BEFORE the codec is
//       touched. On the 3.5" everything is always powered; here
//       the audio section sits behind Audio_PWR and the whole
//       board behind a VBAT latch.
//
//  Pin values are taken from the board's own boot log
//  (i2s: bclk 15, ws 38, dout 45, din 16, mclk 14 / pa: 46) and
//  from config.h in the pala-note project, which targets this
//  same hardware.
// ============================================================

#ifdef BOARD_EPAPER154

#include "board.h"
#include <Wire.h>
#include <es8311.h>
#include <driver/i2s.h>

// ------------------------------------------------------------
//  Identity
// ------------------------------------------------------------
#define BOARD_NAME "shelf-epaper154"
#define BOARD_ROLE "ambient"

// ---- Shared I2C ----
static const int PIN_I2C_SDA = 47;
static const int PIN_I2C_SCL = 48;

// ---- Audio (ES8311) ----
static const int PIN_I2S_MCLK = 14;
static const int PIN_I2S_BCLK = 15;
static const int PIN_I2S_LRCK = 38;
static const int PIN_I2S_DOUT = 45;   // ESP  -> codec (playback)
static const int PIN_I2S_DIN  = 16;   // codec -> ESP  (capture)

// ---- Power rails (all active HIGH) ----
//  VBAT is the latch: the PWR button supplies power momentarily,
//  and firmware must hold this line high or the board dies as
//  soon as the button is released. Assert it FIRST, before
//  anything slow.
static const int PIN_PWR_VBAT  = 17;
static const int PIN_PWR_EPD   = 6;
static const int PIN_PWR_AUDIO = 42;

// ---- Amplifier enable ----
//  Direct equivalent of EXIO_PA_CTRL on the 3.5" board. If this
//  is low the codec configures perfectly and plays into a dead
//  amplifier: healthy I2S throughput, total silence.
static const int PIN_PA_CTRL = 46;

// ---- Buttons ----
static const int PIN_BTN_BOOT = 0;    // "A" - cycle / conversation
static const int PIN_BTN_PWR  = 18;   // "B" - select (usable once latched)

// ============================================================
//  Power
// ============================================================
static void powerRailsOn() {
  pinMode(PIN_PWR_VBAT, OUTPUT);
  digitalWrite(PIN_PWR_VBAT, HIGH);   // latch first, always
  delay(20);

  pinMode(PIN_PWR_EPD, OUTPUT);
  digitalWrite(PIN_PWR_EPD, HIGH);

  pinMode(PIN_PWR_AUDIO, OUTPUT);
  digitalWrite(PIN_PWR_AUDIO, HIGH);

  pinMode(PIN_PA_CTRL, OUTPUT);
  digitalWrite(PIN_PA_CTRL, LOW);     // amp stays off until audio is up

  delay(200);                         // let the rails settle
}

// ============================================================
//  Identity
// ============================================================
const char* boardName() { return BOARD_NAME; }
const char* boardRole() { return BOARD_ROLE; }

uint16_t boardCaps() {
  return CAP_SCREEN
       | CAP_AUDIO_IN
       | CAP_AUDIO_OUT
       | CAP_FULLDUPLEX
       | CAP_BATTERY;
  // Deliberately absent:
  //   CAP_TOUCH    - FT6336 never ACKs on this unit (see notes)
  //   CAP_WAKEWORD - no ASR co-processor, button-triggered only
  //   CAP_LEDS     - single white LED on GPIO3, not addressable
  //   CAP_RTC      - PCF85063 is on the bus but unproven here
}

bool boardHasCap(BoardCap cap) { return (boardCaps() & cap) != 0; }

String boardCapsString() {
  String s;
  uint16_t c = boardCaps();
  if (c & CAP_SCREEN)     s += "screen,";
  if (c & CAP_TOUCH)      s += "touch,";
  if (c & CAP_AUDIO_IN)   s += "audio_in,";
  if (c & CAP_AUDIO_OUT)  s += "audio_out,";
  if (c & CAP_LEDS)       s += "leds,";
  if (c & CAP_HAPTICS)    s += "haptics,";
  if (c & CAP_BATTERY)    s += "battery,";
  if (c & CAP_WAKEWORD)   s += "wakeword,";
  if (c & CAP_FULLDUPLEX) s += "fullduplex,";
  if (c & CAP_RTC)        s += "rtc,";
  if (s.endsWith(",")) s.remove(s.length() - 1);
  return s;
}

// ============================================================
//  Audio - ES8311 codec + I2S
// ============================================================
//  FULL DUPLEX, exactly as on the 3.5" handheld: separate ADC
//  and DAC paths on one I2S port, no mic/speaker switching.
//
//  Every workaround below was established on that board. They
//  are codec-level, not board-level, so they apply here too -
//  the register-clearing in particular is a library bug, not a
//  hardware quirk.
// ============================================================

static ES8311 es8311(&Wire);
static bool     audioReady = false;
static uint32_t audioRate  = 24000;

struct PlayBlock {
  const int16_t* data;
  size_t samples;
};

static QueueHandle_t playQueue = nullptr;
static TaskHandle_t  playTask  = nullptr;
static volatile bool writerBusy = false;
static volatile bool flushRequested = false;

// ------------------------------------------------------------
//  Playback: dedicated writer task pinned to core 0
// ------------------------------------------------------------
//  Same reasoning as the 3.5": feeding I2S from loop() puts every
//  main-loop stall (TLS decrypt, panel refresh) straight into the
//  audio as a dropout. An e-paper full refresh is far longer than
//  any LCD redraw, so this matters MORE here, not less.
// ------------------------------------------------------------
static void playerTask(void*) {
  static int16_t stage[512];        // 256 frames x 2 channels
  PlayBlock blk;

  for (;;) {
    if (xQueueReceive(playQueue, &blk, portMAX_DELAY) != pdTRUE) continue;

    writerBusy = true;
    size_t done = 0;

    while (done < blk.samples && !flushRequested) {
      size_t n = blk.samples - done;
      if (n > 256) n = 256;

      // Mono in, stereo out - the codec reads one slot and we do
      // not know which, so both carry the same sample.
      for (size_t i = 0; i < n; i++) {
        stage[i * 2]     = blk.data[done + i];
        stage[i * 2 + 1] = blk.data[done + i];
      }

      size_t written = 0;
      if (i2s_write(I2S_NUM_0, stage, n * 2 * sizeof(int16_t),
                    &written, portMAX_DELAY) != ESP_OK) {
        break;
      }
      done += written / (2 * sizeof(int16_t));
    }

    writerBusy = false;
  }
}

bool boardIsFullDuplex() { return true; }

bool boardAudioBegin(uint32_t sampleRate) {
  audioRate = sampleRate;

  // Rails before codec. On this board the ES8311 is behind
  // Audio_PWR, so talking to it first simply fails on I2C.
  // (boardInit() has normally done this already; harmless twice,
  // and it keeps AUDIO_ONLY_DIAG builds honest.)
  powerRailsOn();

  // Amplifier on BEFORE codec setup, mirroring the 3.5".
  digitalWrite(PIN_PA_CTRL, HIGH);

  if (!es8311.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000)) {
    Serial.println("[audio] ES8311 NOT FOUND on I2C");
    return false;
  }

  // WORKAROUND - library bug, carried over from the 3.5" board.
  //
  // setSampleRate() and setBitsPerSample() OR their values into
  // registers 0x02, 0x09 and 0x0A without clearing first. begin()
  // already called both at its 48kHz default, so calling them
  // again merges two divider settings into a third that is
  // neither, and the DAC produces nothing.
  es8311.WriteReg(0x02, 0x00);   // pre_div / pre_multi
  es8311.WriteReg(0x09, 0x00);   // SDP in  (bits per sample)
  es8311.WriteReg(0x0A, 0x00);   // SDP out (bits per sample)

  es8311.setSampleRate(sampleRate);
  es8311.setBitsPerSample(16);

  // enableMicrophone(bool) is misnamed: it sets DMIC_ENABLE
  // (bit 6 of reg 0x14), i.e. DIGITAL mic mode. This board's mic
  // is analog on MIC1P/MIC1N, so true points the codec at an
  // unconnected input and capture reads flat near-zero.
  es8311.enableMicrophone(false);   // false = ANALOG mic
  es8311.setMicrophoneGain(6);      // matches the board's own pa_gain: 6
  es8311.setVolume(75);

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX);
  cfg.sample_rate = sampleRate;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  // Stereo on the wire, mono in the application - see playerTask.
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  // 16x512 is ~340ms of runway. Keep it at least this deep here:
  // an e-paper refresh blocks for far longer than an LCD push.
  cfg.dma_buf_count = 16;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  cfg.fixed_mclk = (int)(sampleRate * 256);     // codec expects 256x
  cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) {
    Serial.println("[audio] i2s_driver_install failed");
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.mck_io_num   = PIN_I2S_MCLK;
  pins.bck_io_num   = PIN_I2S_BCLK;
  pins.ws_io_num    = PIN_I2S_LRCK;
  pins.data_out_num = PIN_I2S_DOUT;
  pins.data_in_num  = PIN_I2S_DIN;
  if (i2s_set_pin(I2S_NUM_0, &pins) != ESP_OK) {
    Serial.println("[audio] i2s_set_pin failed");
    return false;
  }

  // NO i2s_set_clk() - with fixed_mclk set it recalculates the
  // dividers and lands on half the intended rate.

  i2s_zero_dma_buffer(I2S_NUM_0);

  playQueue = xQueueCreate(6, sizeof(PlayBlock));
  xTaskCreatePinnedToCore(playerTask, "i2s_writer", 3072, nullptr,
                          configMAX_PRIORITIES - 3, &playTask, 0);
  Serial.println("[audio] I2S writer task on core 0");

  audioReady = true;

  // Re-assert the amp after codec setup, same belt-and-braces as
  // the 3.5" board.
  digitalWrite(PIN_PA_CTRL, HIGH);
  Serial.printf("[audio] ES8311 ready at %uHz, MCLK %uHz\n",
                sampleRate, sampleRate * 256);
  return true;
}

// Full duplex - nothing to claim or release.
static size_t micFilled = 0;

bool boardMicBegin()     { micFilled = 0; return audioReady; }
void boardMicEnd()       {}
bool boardSpeakerBegin() { return audioReady; }
void boardSpeakerEnd()   {}

static int16_t rxStage[512];   // 256 frames x 2 channels

bool boardMicRead(int16_t* buffer, size_t samples) {
  if (!audioReady) return false;

  while (micFilled < samples) {
    size_t wantFrames = samples - micFilled;
    if (wantFrames > 256) wantFrames = 256;

    size_t got = 0;
    // 0 ticks: take what the DMA has now, never block.
    if (i2s_read(I2S_NUM_0, rxStage, wantFrames * 2 * sizeof(int16_t),
                 &got, 0) != ESP_OK) {
      return false;
    }
    size_t framesGot = got / (2 * sizeof(int16_t));
    if (framesGot == 0) return false;      // nothing available yet

    // Keep the left slot; the codec sends the same audio in both.
    for (size_t i = 0; i < framesGot; i++) {
      buffer[micFilled + i] = rxStage[i * 2];
    }
    micFilled += framesGot;
  }

  micFilled = 0;
  return true;
}

bool boardSpeakerPlay(const int16_t* samples, size_t count, uint32_t rate) {
  if (!audioReady || !playQueue) return false;
  (void)rate;                         // fixed at boardAudioBegin()

  PlayBlock blk{samples, count};
  return xQueueSend(playQueue, &blk, 0) == pdTRUE;
}

uint8_t boardSpeakerQueued() {
  if (!playQueue) return 0;
  UBaseType_t waiting = uxQueueMessagesWaiting(playQueue);
  uint32_t depth = waiting + (writerBusy ? 1 : 0);
  return depth > 2 ? 2 : (uint8_t)depth;
}

void boardSpeakerStop() {
  if (!playQueue) return;

  flushRequested = true;
  xQueueReset(playQueue);
  uint32_t start = millis();
  while (writerBusy && millis() - start < 200) delay(2);
  flushRequested = false;

  if (audioReady) i2s_zero_dma_buffer(I2S_NUM_0);
}

void boardSetVolume(uint8_t volume) {
  if (!audioReady) return;

  // ES8311 DAC volume is LOGARITHMIC - reg 0xBF is 0dB, 0.5dB per
  // step. A linear map makes the bottom half inaudible. Same
  // window as the 3.5": roughly -18dB to +6dB.
  if (volume == 0) { es8311.setVolume(0); return; }

  const uint8_t MIN_PCT = 58;
  const uint8_t MAX_PCT = 92;
  uint8_t pct = MIN_PCT + (uint8_t)(((uint32_t)volume * (MAX_PCT - MIN_PCT)) / 255);
  es8311.setVolume(pct);
}

// Beep buffer is static: the writer task plays from the pointer
// rather than copying, so it must never be handed freed memory.
static int16_t beepBuf[7200];        // 300ms at 24kHz

void boardBeep(uint16_t freqHz, uint16_t ms) {
  if (!audioReady || !playQueue) return;

  size_t frames = (audioRate * ms) / 1000;
  if (frames > (sizeof(beepBuf) / sizeof(beepBuf[0]))) {
    frames = sizeof(beepBuf) / sizeof(beepBuf[0]);
  }

  float phase = 0.0f;
  const float step = 2.0f * PI * (float)freqHz / (float)audioRate;
  for (size_t i = 0; i < frames; i++) {
    float env = 1.0f;
    size_t tail = frames / 10;       // fade the tail or it clicks
    if (tail && i > frames - tail) env = (float)(frames - i) / (float)tail;
    beepBuf[i] = (int16_t)(sinf(phase) * 12000.0f * env);
    phase += step;
    if (phase > 2.0f * PI) phase -= 2.0f * PI;
  }

  PlayBlock blk{beepBuf, frames};
  xQueueSend(playQueue, &blk, 0);
}

// ============================================================
//  Buttons
// ============================================================
//  boardButtonPressed() is edge-triggered: true ONCE per press.
//  BOOT (GPIO0) is the wake/conversation button.
//
//  The three-gesture layer (short = cycle, long = select,
//  double = start/end conversation) is proven on this hardware
//  but belongs with the UI work, not here - this interface only
//  needs the single edge.
// ============================================================
static bool btnLast = HIGH;
static uint32_t btnLastChangeMs = 0;

bool boardButtonPressed() {
  bool now = digitalRead(PIN_BTN_BOOT);
  uint32_t t = millis();

  if (now != btnLast && (t - btnLastChangeMs) > 30) {
    btnLastChangeMs = t;
    btnLast = now;
    if (now == LOW) return true;      // falling edge = pressed
  }
  return false;
}

// ============================================================
//  Battery
// ============================================================
//  Plain ADC divider on GPIO4 - no PMU fuel gauge on this board,
//  unlike the 3.5"'s AXP2101. The divider ratio below is a
//  STARTING GUESS (assumes 2:1, the usual arrangement) and has
//  not been measured on hardware. Verify against a known battery
//  voltage before trusting the percentage.
// ============================================================
static const int PIN_BAT_ADC = 4;

int8_t boardBatteryPercent() {
  uint32_t mv = analogReadMilliVolts(PIN_BAT_ADC) * 2;   // UNVERIFIED ratio
  if (mv < 2500) return -1;                              // nothing sensible

  // 3.3V empty, 4.2V full - crude linear map, good enough for a
  // low-battery warning and nothing more.
  int32_t pct = ((int32_t)mv - 3300) * 100 / (4200 - 3300);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int8_t)pct;
}

bool boardIsCharging() { return false; }   // no charge-detect line exposed

// ============================================================
//  Absent hardware - no-ops so shared code calls them freely
// ============================================================
void boardTestTone() {}
void boardHaptic(uint8_t pulses) { (void)pulses; }
void boardSetLeds(uint8_t r, uint8_t g, uint8_t b, float level) {
  (void)r; (void)g; (void)b; (void)level;
}
void boardLedsUpdate() {}

BoardTouch boardTouch() { return BoardTouch{}; }   // no touch on this unit
void boardPollTouch() {}

void boardWakeWordBegin(BoardWakeHandler onWake, BoardWakeHandler onEnd) {
  (void)onWake; (void)onEnd;         // no ASR co-processor
}

// RTC: PCF85063 is on this bus at 0x51 and Waveshare's own example
// drives it, but it has not been proven from this codebase yet.
// Reporting false is honest; the relay supplies time anyway.
bool boardRtcRead(struct tm& out)       { (void)out; return false; }
bool boardRtcWrite(const struct tm& in) { (void)in;  return false; }

// ============================================================
//  Lifecycle
// ============================================================
void boardInit() {
  Serial.begin(115200);
  delay(200);

  // FIRST thing, before anything slow: hold the power latch, or
  // the board dies the moment the PWR button is released.
  powerRailsOn();
  Serial.println("[board] " BOARD_NAME " rails up");

  pinMode(PIN_BTN_BOOT, INPUT_PULLUP);
  pinMode(PIN_BTN_PWR,  INPUT_PULLUP);
  btnLast = digitalRead(PIN_BTN_BOOT);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000);

#if AUDIO_ONLY_DIAG
  // Audio path and nothing else - no panel, no WiFi, no relay.
  Serial.println("[board] AUDIO_ONLY_DIAG - display skipped");
#else
  // TODO: display bring-up. See the note accompanying this file -
  // boardDisplay() cannot be satisfied by LovyanGFX on an e-paper
  // panel, and that decision is still open.
#endif
}

void boardUpdate() {
  // No touch to poll, no ASR to service. Button edges are read on
  // demand via boardButtonPressed().
}

#endif // BOARD_EPAPER154
