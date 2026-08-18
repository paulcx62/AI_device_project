// ============================================================
//  board_waveshare.cpp - Waveshare ESP32-S3-Touch-LCD-3.5
//                        (hand-held, touch activated)
// ============================================================
//  Pin assignments below are taken from the OFFICIAL SCHEMATIC
//  netlist, not guessed. Two of them are easy to get wrong and
//  fail silently:
//
//   * LCD_CS is NOT on a GPIO. The net reaches only the panel
//     connector and a resistor - the display is alone on that
//     SPI bus, so chip select is tied off. Pass -1.
//
//   * LCD_RST and the AUDIO AMPLIFIER ENABLE are on a TCA9554
//     I2C expander, not on GPIOs. The codec will initialise
//     perfectly and produce silence if EXIO7 is never raised.
//
//  Everything hangs off ONE shared I2C bus (SDA 8 / SCL 7):
//  touch, codec, PMU, RTC, IMU and the expander.
// ============================================================

#ifdef BOARD_WAVESHARE_S3

#include "board.h"
#include <Wire.h>
#include <es8311.h>
#include <driver/i2s.h>

// ---- LCD (ST7796 over SPI) ----
static const int PIN_LCD_SCLK = 5;
static const int PIN_LCD_MOSI = 1;
static const int PIN_LCD_MISO = 2;
static const int PIN_LCD_DC   = 3;
static const int PIN_LCD_BL   = 6;
static const int PIN_LCD_CS   = -1;   // tied off - see header

// ---- Shared I2C ----
static const int PIN_I2C_SDA = 8;
static const int PIN_I2C_SCL = 7;

// ---- Audio (ES8311) ----
static const int PIN_I2S_MCLK   = 12;
static const int PIN_I2S_BCLK   = 13;
static const int PIN_I2S_LRCK   = 15;
static const int PIN_I2S_DOUT   = 16;   // ESP -> codec (playback)
static const int PIN_I2S_DIN    = 14;   // codec -> ESP (capture)

// ---- TCA9554 expander ----
static const uint8_t TCA9554_ADDR   = 0x20;
static const uint8_t TCA9554_OUTPUT = 0x01;   // output port register
static const uint8_t TCA9554_CONFIG = 0x03;   // direction register
static const uint8_t TCA9554_INPUT  = 0x00;   // input port register
static const uint8_t EXIO_LCD_RST  = 1;
static const uint8_t EXIO_PA_CTRL  = 7;       // amplifier enable
static const uint8_t EXIO_PWR_BTN  = 6;       // power button (input)
static const uint8_t EXIO_TP_INT   = 2;       // touch interrupt (input)

// Direction mask: 1 = input, 0 = output.
//   out: 0 CAM_PWDN, 1 LCD_RST, 3 SD_CS, 7 PA_CTRL
//   in : 2 TP_INT, 4 RTC_INT, 5 AXP_IRQ, 6 PWR button
// Configuring the whole port as outputs (0x00) drives those four
// input lines low, which among other things stops the power button
// ever reading as pressed.
static const uint8_t TCA9554_DIRECTION = 0x74;

static uint8_t exioState = 0x00;

static void exioWrite(uint8_t pin, bool high) {
  if (high) exioState |= (1 << pin);
  else      exioState &= ~(1 << pin);
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(TCA9554_OUTPUT);
  Wire.write(exioState);
  Wire.endTransmission();
}

// Prints every device that answers on the shared bus. Invaluable when
// something "isn't found": it distinguishes a wiring/address problem
// (device absent from the scan) from an unpowered one.
//
// Expected on this board:
//   0x18 ES8311 codec      (CE grounded -> 0x18, not 0x19)
//   0x20 TCA9554 expander
//   0x34 AXP2101 PMU
//   0x38 FT6336 touch
//   0x51 PCF85063 RTC
//   0x6B QMI8658 IMU
static void i2cScan() {
  Serial.println("[i2c] scanning...");
  uint8_t found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      const char* who = "?";
      switch (addr) {
        case 0x18: who = "ES8311 codec";   break;
        case 0x19: who = "ES8311 (CE high)"; break;
        case 0x20: who = "TCA9554 expander"; break;
        case 0x34: who = "AXP2101 PMU";    break;
        case 0x38: who = "FT6336 touch";   break;
        case 0x51: who = "PCF85063 RTC";   break;
        case 0x6A:
        case 0x6B: who = "QMI8658 IMU";    break;
      }
      Serial.printf("[i2c]   0x%02X  %s\n", addr, who);
      found++;
    }
  }
  Serial.printf("[i2c] %u device(s)\n", found);
}

static uint8_t exioRead() {
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(TCA9554_OUTPUT);
  if (Wire.endTransmission(false) != 0) return 0xFF;
  if (Wire.requestFrom((uint8_t)TCA9554_ADDR, (uint8_t)1) != 1) return 0xFF;
  return Wire.read();
}

// Read the expander's INPUT port (the physical pin states).
static uint8_t exioReadInputs() {
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(TCA9554_INPUT);
  if (Wire.endTransmission(false) != 0) return 0xFF;
  if (Wire.requestFrom((uint8_t)TCA9554_ADDR, (uint8_t)1) != 1) return 0xFF;
  return Wire.read();
}

static void exioBegin() {
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(TCA9554_CONFIG);
  Wire.write(TCA9554_DIRECTION);
  bool ok = (Wire.endTransmission() == 0);
  Serial.printf("[board] TCA9554 expander %s\n", ok ? "ok" : "NOT FOUND");
  exioState = 0x00;

  // Proper reset pulse for the panel. LovyanGFX has pin_rst = -1
  // because the line is on this expander, so it CANNOT reset the
  // panel itself - the timing here is the only reset it gets.
  //
  // The ST7796 needs roughly 120ms after reset is released before it
  // will accept commands. Releasing it 20ms before display.init()
  // leaves the panel ignoring the init sequence, which looks exactly
  // like a dead display: backlight on, nothing drawn.
  exioWrite(EXIO_LCD_RST, false);
  delay(30);
  exioWrite(EXIO_LCD_RST, true);
  delay(150);
}

// ============================================================
//  Display
// ============================================================
class LGFX_Waveshare : public lgfx::LGFX_Device {
  lgfx::Panel_ST7796 _panel;
  lgfx::Bus_SPI      _bus;
  lgfx::Light_PWM    _light;

public:
  LGFX_Waveshare() {
    {
      auto cfg = _bus.config();
      cfg.spi_host   = SPI2_HOST;
      cfg.spi_mode   = 0;
      cfg.freq_write = 20000000;   // conservative for bring-up; raise later
      cfg.freq_read  = 16000000;
      cfg.spi_3wire  = false;
      cfg.use_lock   = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_LCD_SCLK;
      cfg.pin_mosi = PIN_LCD_MOSI;
      cfg.pin_miso = PIN_LCD_MISO;
      cfg.pin_dc   = PIN_LCD_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs   = PIN_LCD_CS;   // -1: hardwired, panel alone on the bus
      cfg.pin_rst  = -1;           // on the expander, released in exioBegin()
      cfg.pin_busy = -1;
      cfg.panel_width      = 320;
      cfg.panel_height     = 480;
      cfg.memory_width     = 320;
      cfg.memory_height    = 480;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.readable  = true;
      cfg.invert    = true;        // IPS panel; flip if colours look wrong
      cfg.rgb_order = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl = PIN_LCD_BL;
      cfg.invert = false;
      cfg.freq   = 44100;
      cfg.pwm_channel = 7;
      _light.config(cfg);
      _panel.setLight(&_light);
    }
    setPanel(&_panel);
  }
};

static LGFX_Waveshare display;
static BoardTouch currentTouch;
static bool lastTouchDown = false;

// Latched until something consumes it, so a press detected by any
// poll survives until the main loop next looks. Without this, a tap
// caught by a pump poll would be overwritten by the following poll
// before the loop ever saw justPressed.
static bool pressLatched = false;

// ------------------------------------------------------------
//  FT6336 touch - read directly over Wire, NOT via LovyanGFX
// ------------------------------------------------------------
//  LovyanGFX drives I2C with its own ESP-IDF driver. Letting it
//  manage the touch means TWO drivers own I2C port 0, and the
//  second one to initialise breaks the first: Wire transactions
//  then fail, so the codec, PMU and IO expander all stop
//  answering ("bus already initialized" in the log). The codec
//  ACKs during a boot scan and mysteriously vanishes afterwards.
//
//  Everything on this board shares one bus, so Wire owns it and
//  we read the 5 touch registers by hand. It is barely any code:
//    0x02 = touch count, 0x03/0x04 = X hi/lo, 0x05/0x06 = Y hi/lo
// ------------------------------------------------------------
static const uint8_t FT6336_ADDR = 0x38;

static bool readTouch(int16_t& x, int16_t& y) {
  Wire.beginTransmission(FT6336_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)FT6336_ADDR, (uint8_t)5) != 5) return false;

  uint8_t count = Wire.read();
  uint8_t xh = Wire.read(), xl = Wire.read();
  uint8_t yh = Wire.read(), yl = Wire.read();

  // ---- validate before believing any of it ----
  //
  // This bus is shared with the codec, the PMU and the expander, and
  // we poll it several times per loop. A collided or partial read
  // returns plausible-looking bytes, and an unchecked non-zero count
  // becomes a phantom press - the device drops into listening on its
  // own.

  count &= 0x0F;
  if (count < 1 || count > 2) return false;      // FT6336 tracks 2 points

  // Event flag in the top 2 bits of XH: 0 = press, 1 = lift,
  // 2 = contact, 3 = no event. Three means there is nothing there.
  uint8_t event = (xh >> 6) & 0x03;
  if (event == 3) return false;

  int16_t tx = ((xh & 0x0F) << 8) | xl;
  int16_t ty = ((yh & 0x0F) << 8) | yl;

  auto& lcd = boardDisplay();
  if (tx < 0 || ty < 0 || tx >= lcd.width() || ty >= lcd.height()) return false;

  x = tx;
  y = ty;
  return true;
}

// ============================================================
//  Identity
// ============================================================
const char* boardName() { return BOARD_NAME; }
const char* boardRole() { return BOARD_ROLE; }

uint16_t boardCaps() {
  // No LED bar and no vibration motor, so the relay simply won't
  // offer set_leds or a haptic tool while this board is connected.
  //
  // CAP_FULLDUPLEX because the ES8311 is a real codec with separate
  // ADC and DAC paths (IO14 in, IO16 out) - unlike the Core2, there
  // is no single I2S peripheral to fight over, so capture and
  // playback can run together.
  //
  // No CAP_WAKEWORD: this device is touch-started by design.
  return CAP_SCREEN | CAP_TOUCH | CAP_AUDIO_IN | CAP_AUDIO_OUT |
         CAP_BATTERY | CAP_FULLDUPLEX | CAP_RTC;
}

bool boardHasCap(BoardCap cap) { return (boardCaps() & cap) != 0; }

String boardCapsString() {
  String s;
  uint16_t c = boardCaps();
  if (c & CAP_SCREEN)     s += "screen,";
  if (c & CAP_TOUCH)      s += "touch,";
  if (c & CAP_AUDIO_IN)   s += "mic,";
  if (c & CAP_AUDIO_OUT)  s += "speaker,";
  if (c & CAP_BATTERY)    s += "battery,";
  if (c & CAP_FULLDUPLEX) s += "fullduplex,";
  if (s.endsWith(",")) s.remove(s.length() - 1);
  return s;
}

// ============================================================
//  Lifecycle
// ============================================================
void boardInit() {
  Serial.begin(115200);

  // The S3 has no USB-serial chip - Serial IS the native USB, which
  // re-enumerates on every boot. Anything printed before the host has
  // re-attached is lost, which makes early startup look silent even
  // when it ran fine. Wait for the port, with a timeout so a device
  // running on battery (no host at all) still boots.
  uint32_t waitStart = millis();
  while (!Serial && (millis() - waitStart < 5000)) delay(10);
  delay(600);
  Serial.println();
  Serial.println("[boot] serial attached");

  // I2C first: the expander has to release the panel from reset
  // before the display will do anything at all.
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000);
  i2cScan();
  exioBegin();      // includes the panel reset pulse and settle time

  pinMode(0, INPUT_PULLUP);        // BOOT button candidate

  display.init();
  display.setRotation(0);          // 0 = portrait 320x480
  display.setBrightness(200);

  // (The red/green/blue bring-up test lived here. Removed now that
  // the panel is known good - main.cpp paints a splash instead.)

  Serial.printf("[board] %s (%s) caps=%s\n",
                boardName(), boardRole(), boardCapsString().c_str());
  Serial.printf("[board] display %dx%d\n", display.width(), display.height());
}

// ------------------------------------------------------------
//  Button scout (temporary)
// ------------------------------------------------------------
//  Logs any change on the candidate wake buttons so we can see what
//  is actually usable before designing sleep/wake around one.
//
//  IO0 is the BOOT button on most S3 boards, but on THIS board the
//  schematic also routes it to the IMU's INT1 - so it may not be
//  usable as a button at all. The expander's EXIO6 carries the power
//  button. Press each in turn and watch the log.
// ------------------------------------------------------------
//  Off now that both buttons are identified. Note that the expander
//  input byte also carries TP_INT (bit 2), so this logs every touch
//  as well - it looks like spurious button activity but bit 6 is the
//  only bit boardButtonPressed() reads.
static const bool DEBUG_BUTTON_SCOUT = false;

static void buttonScout() {
  if (!DEBUG_BUTTON_SCOUT) return;
  static uint32_t lastMs = 0;
  if (millis() - lastMs < 100) return;
  lastMs = millis();

  static int lastIo0 = -1;
  static uint8_t lastInputs = 0xFF;

  int io0 = digitalRead(0);
  uint8_t inputs = exioReadInputs();

  if (io0 != lastIo0) {
    lastIo0 = io0;
    Serial.printf("[btn] IO0 (BOOT) = %d\n", io0);
  }
  if (inputs != lastInputs) {
    Serial.printf("[btn] expander inputs = 0x%02X  (PWR bit6 = %d, TP bit2 = %d)\n",
                  inputs, (inputs >> EXIO_PWR_BTN) & 1, (inputs >> EXIO_TP_INT) & 1);
    lastInputs = inputs;
  }
}

void boardPollTouch() {
  int16_t x = 0, y = 0;
  bool raw = readTouch(x, y);

  // A press must be seen twice in a row before it counts. Polling
  // happens several times per loop, so this costs a couple of
  // milliseconds of latency and rejects the single-sample glitches
  // that a shared, busy I2C bus throws up.
  static bool lastRaw = false;
  bool down = raw && lastRaw;
  lastRaw = raw;

  if (down) { currentTouch.x = x; currentTouch.y = y; }
  if (down && !lastTouchDown) pressLatched = true;
  currentTouch.pressed = down;
  lastTouchDown = down;
}

void boardUpdate() {
  buttonScout();
  boardPollTouch();
}

BoardTouch boardTouch() {
  BoardTouch t = currentTouch;
  t.justPressed = pressLatched;
  pressLatched = false;      // consume it
  return t;
}

lgfx::LGFX_Device& boardDisplay() { return display; }
void boardSetBrightness(uint8_t level) { display.setBrightness(level); }
void boardDisplaySleep() { display.setBrightness(0); display.sleep(); }
void boardDisplayWake()  { display.wakeup(); }

// ============================================================
//  Audio - ES8311 codec + I2S
// ============================================================
//  FULL DUPLEX: the codec has separate ADC and DAC paths, so
//  capture and playback run at the same time on one I2S port.
//  None of the Core2's mic/speaker switching applies here.
//
//  The ES8311 library's coefficient table has an entry for
//  24000Hz at a 6.144MHz MCLK (rate x 256), which is what this
//  project uses - so there is no need to run at the demo's 48kHz
//  and resample.
// ============================================================

static ES8311 es8311(&Wire);
static bool audioReady = false;
static uint32_t audioRate = 24000;

// ------------------------------------------------------------
//  Playback: a dedicated writer task, NOT loop()
// ------------------------------------------------------------
//  Feeding I2S from loop() means every stall in the main loop is a
//  hole in the sound - a TLS decrypt of a 12KB frame, a sprite
//  push, an I2C read. That was the choppiness: the data was always
//  arriving intact (Repeat proved it) but the DMA ran dry between
//  writes.
//
//  M5Unified solves this on the Core2 with its own FreeRTOS task
//  pinned to the other core, which is why that board streams
//  smoothly. This does the same thing here.
//
//  The task blocks in i2s_write with portMAX_DELAY, so it is paced
//  by the hardware itself at exactly real time and cannot spin.
//  loop() only hands over pointers.
//
//  Safe to pass raw pointers: they point into the audio layer's
//  ~54 second PCM ring, so the writer cannot lap round to a block
//  still being played.
// ------------------------------------------------------------
struct PlayBlock {
  const int16_t* data;
  size_t samples;
};

static QueueHandle_t playQueue = nullptr;
static TaskHandle_t  playTask = nullptr;
static volatile bool writerBusy = false;
static volatile bool flushRequested = false;

static uint32_t i2sBytesWritten = 0;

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

      // Mono in, stereo out: the codec reads one slot and we do not
      // know which, so both carry the same sample.
      for (size_t i = 0; i < n; i++) {
        stage[i * 2]     = blk.data[done + i];
        stage[i * 2 + 1] = blk.data[done + i];
      }

      size_t written = 0;
      // Blocking write - this is the whole point. The task sleeps
      // until the DMA has room, so it is paced by the peripheral
      // and never competes with the main loop.
      if (i2s_write(I2S_NUM_0, stage, n * 2 * sizeof(int16_t),
                    &written, portMAX_DELAY) != ESP_OK) {
        break;
      }
      done += written / (2 * sizeof(int16_t));
      i2sBytesWritten += written / 2;
    }

    writerBusy = false;
  }
}

bool boardIsFullDuplex() { return true; }

bool boardAudioBegin(uint32_t sampleRate) {
  audioRate = sampleRate;

  // Enable the NS4150B power amplifier FIRST. Without this the codec
  // configures perfectly and the speaker stays silent - the single
  // most likely cause of "no audio" on this board.
  exioWrite(EXIO_PA_CTRL, true);

  if (!es8311.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000)) {
    Serial.println("[audio] ES8311 NOT FOUND on I2C");
    return false;
  }
  // WORKAROUND for a bug in this ES8311 library.
  //
  // setSampleRate() and setBitsPerSample() OR their values into
  // registers 0x02, 0x09 and 0x0A without clearing the existing bits
  // first. begin() already calls both (for its 48kHz default), so
  // calling them again for 24kHz merges two different divider
  // settings into a configuration that is neither - and the DAC
  // produces nothing.
  //
  // Zero those registers so the values below land cleanly.
  es8311.WriteReg(0x02, 0x00);   // pre_div / pre_multi
  es8311.WriteReg(0x09, 0x00);   // SDP in  (bits per sample)
  es8311.WriteReg(0x0A, 0x00);   // SDP out (bits per sample)

  es8311.setSampleRate(sampleRate);
  es8311.setBitsPerSample(16);
  // NOTE the misleading name: this library's enableMicrophone(bool)
  // sets bit 6 of register 0x14, which is DMIC_ENABLE - digital
  // microphone mode. Espressif's own driver calls the same parameter
  // "digital_mic". This board has an ANALOG mic on MIC1P/MIC1N, so
  // passing true points the codec at an input that isn't connected
  // and the capture reads a flat near-zero level.
  es8311.enableMicrophone(false);   // false = ANALOG mic
  es8311.setMicrophoneGain(6);      // 0-7; analog mic needs decent gain
  es8311.setVolume(75);

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX);
  cfg.sample_rate = sampleRate;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  // STEREO on the wire, mono in the application.
  //
  // In mono mode the ESP32 fills only one slot and the ES8311 reads
  // the other, so the codec receives digital silence - perfect I2S
  // throughput, enabled amplifier, no sound. Sending the same sample
  // in BOTH slots is slot-agnostic: it works whichever one the codec
  // is listening to. Conversion happens in the read/write helpers.
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  // Runway matters more than memory here. 8x256 is only ~85ms, so any
  // loop iteration longer than that (TLS decrypt of a 12KB frame, a
  // screen redraw) empties the DMA and the output stutters or repeats
  // the last buffer. 16x512 gives ~340ms, which covers the worst
  // spikes - the same depth the Core2 build needed.
  cfg.dma_buf_count = 16;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  cfg.fixed_mclk = (int)(sampleRate * 256);         // codec expects 256x
  cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) {
    Serial.println("[audio] i2s_driver_install failed");
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.mck_io_num   = PIN_I2S_MCLK;
  pins.bck_io_num   = PIN_I2S_BCLK;
  pins.ws_io_num    = PIN_I2S_LRCK;
  pins.data_out_num = PIN_I2S_DOUT;   // ESP -> codec
  pins.data_in_num  = PIN_I2S_DIN;    // codec -> ESP
  if (i2s_set_pin(I2S_NUM_0, &pins) != ESP_OK) {
    Serial.println("[audio] i2s_set_pin failed");
    return false;
  }

  // NO i2s_set_clk() here on purpose.
  //
  // The install config above already specifies sample_rate,
  // RIGHT_LEFT stereo and fixed_mclk. Calling i2s_set_clk() as well
  // makes the driver recalculate the dividers, and with fixed_mclk
  // set it lands on HALF the intended rate - audio plays deep and
  // slow, and throughput reads ~24000 bytes/sec instead of ~48000.

  i2s_zero_dma_buffer(I2S_NUM_0);

  // Queue is short on purpose: it only has to cover the gap between
  // loop() iterations, and the audio layer's PCM ring is the real
  // buffer. Pinned to core 0 because the Arduino loop owns core 1.
  playQueue = xQueueCreate(6, sizeof(PlayBlock));
  xTaskCreatePinnedToCore(playerTask, "i2s_writer", 3072, nullptr,
                          configMAX_PRIORITIES - 3, &playTask, 0);
  Serial.println("[audio] I2S writer task on core 0");

  audioReady = true;

  // Re-assert the amplifier enable AFTER codec setup, and read the
  // expander back to prove it actually took. EXIO7 drives the
  // NS4150B's CTRL pin; if it is low the codec plays perfectly into
  // a disabled amplifier and the result is silence with completely
  // healthy-looking I2S throughput.
  exioWrite(EXIO_PA_CTRL, true);
  Serial.printf("[audio] expander output reg = 0x%02X (bit7 = amp enable)\n",
                exioRead());

  // Boot tone tests and the register dump lived here during bring-up.
  // Removed now that output is working; git history has them if a
  // future board needs the same isolation steps.
  Serial.printf("[audio] ES8311 ready at %uHz, MCLK %uHz\n",
                sampleRate, sampleRate * 256);
  return true;
}

// Full duplex - nothing to claim or release, so these just report
// readiness rather than switching anything.
// Capture is the mirror image of playback: i2s_read returns whatever
// is in the DMA now, so a chunk is assembled across several calls and
// only reported complete once it is full.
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
  // Never block the caller - this runs on the audio path. A full
  // queue simply means "not now", and the layer above retries.
  return xQueueSend(playQueue, &blk, 0) == pdTRUE;
}

// 0 = idle, 1 = one block outstanding, 2 = busy. The audio layer
// feeds while this is below 2, which gives back-pressure for free.
uint8_t boardSpeakerQueued() {
  if (!playQueue) return 0;
  UBaseType_t waiting = uxQueueMessagesWaiting(playQueue);
  uint32_t depth = waiting + (writerBusy ? 1 : 0);
  return depth > 2 ? 2 : (uint8_t)depth;
}

void boardSpeakerStop() {
  if (!playQueue) return;

  // Tell the writer to abandon the block it is in, drop anything
  // queued behind it, then let it settle before the caller starts
  // reusing that memory.
  flushRequested = true;
  xQueueReset(playQueue);
  uint32_t start = millis();
  while (writerBusy && millis() - start < 200) delay(2);
  flushRequested = false;

  if (audioReady) i2s_zero_dma_buffer(I2S_NUM_0);
}

void boardSetVolume(uint8_t volume) {
  if (!audioReady) return;

  // The ES8311's DAC volume is LOGARITHMIC: register 0xBF is 0dB and
  // each step is 0.5dB, so register 0x7F is about -32dB. Mapping a
  // slider linearly onto 0-100% therefore makes the bottom half
  // inaudible and crams everything useful into the top - it reads as
  // "the volume cuts out at halfway".
  //
  // Map instead onto the range that is actually useful on this
  // speaker: roughly -18dB to +6dB. Zero still means silence.
  if (volume == 0) { es8311.setVolume(0); return; }

  const uint8_t MIN_PCT = 58;    // ~-18dB, quiet but clearly audible
  const uint8_t MAX_PCT = 92;    // ~+6dB, before it distorts
  uint8_t pct = MIN_PCT + (uint8_t)(((uint32_t)volume * (MAX_PCT - MIN_PCT)) / 255);
  es8311.setVolume(pct);
}

// ============================================================
//  Absent hardware - no-ops so shared code calls them freely
// ============================================================
void boardTestTone() {}   // diagnostic, Core2 only

// Beep buffer. Static so the writer task - which plays from the
// pointer rather than copying - can never be handed freed memory.
// 300ms at 24kHz is 7200 samples; anything longer than the buffer
// is simply truncated.
static int16_t beepBuf[7200];

void boardBeep(uint16_t freqHz, uint16_t ms) {
  if (!audioReady || !playQueue) return;

  size_t frames = (audioRate * ms) / 1000;
  if (frames > (sizeof(beepBuf) / sizeof(beepBuf[0]))) {
    frames = sizeof(beepBuf) / sizeof(beepBuf[0]);
  }

  float phase = 0.0f;
  const float step = 2.0f * PI * (float)freqHz / (float)audioRate;
  for (size_t i = 0; i < frames; i++) {
    // Fade the last 10% out: a tone cut off mid-cycle clicks.
    float env = 1.0f;
    size_t tail = frames / 10;
    if (tail && i > frames - tail) env = (float)(frames - i) / (float)tail;
    beepBuf[i] = (int16_t)(sinf(phase) * 12000.0f * env);
    phase += step;
    if (phase > 2.0f * PI) phase -= 2.0f * PI;
  }

  PlayBlock blk{beepBuf, frames};
  xQueueSend(playQueue, &blk, 0);
}

void boardHaptic(uint8_t pulses) { (void)pulses; }
void boardSetLeds(uint8_t r, uint8_t g, uint8_t b, float level) {
  (void)r; (void)g; (void)b; (void)level;
}
void boardLedsUpdate() {}

// ------------------------------------------------------------
//  AXP2101 power management at 0x34
// ------------------------------------------------------------
//  The PMU has its own fuel gauge, so the percentage is read
//  straight out rather than being guessed from a voltage curve -
//  which is worth having, because lithium voltage barely moves
//  across the middle of its range and any curve fit there is
//  mostly fiction.
//
//    0xA4  battery percentage, 0-100
//    0x01  status: bits [6:5] 00 standby, 01 charging, 10 discharging
//    0x00  bit 3 set when a battery is actually present
// ------------------------------------------------------------
static const uint8_t AXP2101_ADDR = 0x34;

static bool axpRead(uint8_t reg, uint8_t& out) {
  Wire.beginTransmission(AXP2101_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)AXP2101_ADDR, (uint8_t)1) != 1) return false;
  out = Wire.read();
  return true;
}

int8_t boardBatteryPercent() {
  uint8_t status;
  // No battery fitted (USB only) - report unknown rather than 0%,
  // which would otherwise look like a flat cell.
  if (axpRead(0x00, status) && !(status & 0x08)) return -1;

  uint8_t pct;
  if (!axpRead(0xA4, pct)) return -1;
  if (pct > 100) return -1;          // gauge not settled yet
  return (int8_t)pct;
}

bool boardIsCharging() {
  uint8_t st;
  if (!axpRead(0x01, st)) return false;
  return ((st >> 5) & 0x03) == 0x01;
}

void boardWakeWordBegin(BoardWakeHandler onWake, BoardWakeHandler onEnd) {
  (void)onWake; (void)onEnd;    // no wake word on this device by design
}

// ------------------------------------------------------------
//  PCF85063 RTC at 0x51
// ------------------------------------------------------------
//  Registers 0x04..0x0A hold seconds through years, all BCD.
//  Bit 7 of the seconds register is the oscillator-stopped flag:
//  set means the clock lost power and whatever it reports is
//  meaningless, which is how we know to ask the relay for the time.
// ------------------------------------------------------------
static const uint8_t PCF85063_ADDR = 0x51;

static uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool boardRtcRead(struct tm& out) {
  Wire.beginTransmission(PCF85063_ADDR);
  Wire.write(0x04);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)PCF85063_ADDR, (uint8_t)7) != 7) return false;

  uint8_t sec = Wire.read();
  uint8_t min = Wire.read();
  uint8_t hour = Wire.read();
  uint8_t day = Wire.read();
  uint8_t wday = Wire.read();
  uint8_t mon = Wire.read();
  uint8_t year = Wire.read();

  if (sec & 0x80) return false;      // oscillator stopped - time is junk

  out.tm_sec  = bcd2dec(sec & 0x7F);
  out.tm_min  = bcd2dec(min & 0x7F);
  out.tm_hour = bcd2dec(hour & 0x3F);
  out.tm_mday = bcd2dec(day & 0x3F);
  out.tm_wday = wday & 0x07;
  out.tm_mon  = bcd2dec(mon & 0x1F) - 1;
  out.tm_year = bcd2dec(year) + 100;      // PCF counts from 2000
  return true;
}

bool boardRtcWrite(const struct tm& in) {
  Wire.beginTransmission(PCF85063_ADDR);
  Wire.write(0x04);
  Wire.write(dec2bcd(in.tm_sec) & 0x7F);   // clearing bit 7 starts it
  Wire.write(dec2bcd(in.tm_min));
  Wire.write(dec2bcd(in.tm_hour));
  Wire.write(dec2bcd(in.tm_mday));
  Wire.write(in.tm_wday & 0x07);
  Wire.write(dec2bcd(in.tm_mon + 1));
  Wire.write(dec2bcd(in.tm_year % 100));
  return Wire.endTransmission() == 0;
}

// Power button on expander EXIO6. Active HIGH: reads 0 idle, 1 while
// held. BOOT (IO0) also works as a button on this board, but is left
// alone so it keeps its download-mode role.
bool boardButtonPressed() {
  static bool lastState = false;
  static uint32_t lastChangeMs = 0;

  uint8_t inputs = exioReadInputs();
  if (inputs == 0xFF) return false;              // I2C read failed
  bool now = (inputs >> EXIO_PWR_BTN) & 1;

  if (now == lastState) return false;
  if (millis() - lastChangeMs < 50) return false;   // debounce
  lastChangeMs = millis();
  lastState = now;

  return now;    // fire on press, not release
}

#endif // BOARD_WAVESHARE_S3
