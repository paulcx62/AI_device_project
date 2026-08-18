// ============================================================
//  audio_bench.cpp - the WORKING bench sketch, built by PlatformIO
// ============================================================
//  Identical code to the Arduino IDE sketch that produces a tone.
//  The only thing that changes is the toolchain and the M5Unified
//  version resolved from the registry.
//
//  Build:  pio run -e audiotest -t upload
//
//  Tone here  -> the toolchain is fine, and the fault is in the
//                firmware after all
//  Silent here -> same source, different result: it is the build
//                environment or the M5Unified version, not our code
// ============================================================

/*
  ============================================================
   Step 7: does configuring the MIC break the module?
  ============================================================
   Built on step 2, which proved I2C works and the module
   answers at 0x10 (codec) and 0x33 (STM32 helper).

   WHY THE PREVIOUS ATTEMPTS CRASHED
     Including <driver/i2s.h> links ESP-IDF's LEGACY I2S driver.
     M5Unified uses the newer one, and the two cannot coexist -
     the runtime check aborts during M5.begin() with

       ADC: CONFLICT! driver_ng is not allowed to be used
            with the legacy driver

     which is why nothing appeared on screen or serial: it never
     reached the first line of setup(). Step 3a worked precisely
     because it did not include that header.

   SO: no raw I2S here. M5Unified already owns the peripheral, so
   we point ITS speaker at the module's pins instead. That also
   means anything built on this drops straight into the main
   project, which already uses M5.Speaker.

   BtnA  tone       BtnB  dump codec registers
   BtnC  cycle output volume

   SETUP
     Module A/B jumper on A. Bottom2 off. Powered speaker or
     headphones in the TRRS (combo) jack - the TRS jack is
     input only.

   NOTE ON THE ADC
     The input path is deliberately powered down. It needs
     M-Bus pin 26 (GPIO34), which the M5GO Bottom2's microphone
     drives continuously - a hardware conflict with no software
     fix. A speaker test does not need it.

   Board: M5Core2      Monitor: 115200
  ============================================================
*/

#include <Arduino.h>
#include <M5Unified.h>
#include "soc/io_mux_reg.h"     // register definitions only - no driver

static const uint8_t ADDR_ES8388 = 0x10;

// Module Audio, Configuration A. Note MCLK is NOT listed: M5's
// speaker config has no master-clock pin. If the codec stays
// silent with everything else reporting fine, that is the reason
// and the next thing to solve - do not assume the pins are wrong.
static const int PIN_SCLK = 19;
static const int PIN_LRCK = 27;
static const int PIN_DOUT = 2;

// 24000, NOT the 44100 the bench test used.
//
// This is the one variable that changed between the working bench
// test and the broken integration. MCLK comes out of CLK_OUT1 as
// I2S0's internal clock, and the codec is told in register 0x18 to
// expect exactly 256x the sample rate. If that ratio only happens
// to hold at 44.1kHz, this sketch will be silent - which would
// explain the integration precisely, and without touching the
// assistant firmware to find out.
static const uint32_t SAMPLE_RATE = 24000;

// Flip this, reflash, compare. That is the whole experiment.
static const bool CONFIGURE_MIC = true;

static bool ready = false;
static uint8_t outVolume = 0x1E;      // 0x00..0x21, 0x21 = loudest
static int row = 0;

// ------------------------------------------------------------
static void say(const char* text, uint16_t colour = TFT_WHITE) {
  M5.Display.setTextColor(colour, TFT_BLACK);
  M5.Display.setTextDatum(top_left);
  M5.Display.setTextSize(2);
  M5.Display.drawString(text, 8, 30 + row * 22);
  row++;
  Serial.println(text);
}

static void status(const char* text, uint16_t colour = TFT_CYAN) {
  M5.Display.fillRect(0, 200, M5.Display.width(), 26, TFT_BLACK);
  M5.Display.setTextColor(colour, TFT_BLACK);
  M5.Display.setTextDatum(top_center);
  M5.Display.setTextSize(2);
  M5.Display.drawString(text, M5.Display.width() / 2, 202);
  M5.Display.setTextDatum(top_left);
  Serial.printf("[test] %s\n", text);
}

// ------------------------------------------------------------
//  ES8388 registers
// ------------------------------------------------------------
// Via M5Unified's I2C, NOT Arduino Wire. The Core2's touch
// controller shares this bus and M5Unified owns it - Wire.begin()
// on the same pins stops touch responding, and on this board the
// buttons ARE touch zones. That is why BtnA did nothing earlier.
static bool wr(uint8_t reg, uint8_t val) {
  return M5.In_I2C.writeRegister8(ADDR_ES8388, reg, val, 100000);
}

static uint8_t rd(uint8_t reg) {
  return M5.In_I2C.readRegister8(ADDR_ES8388, reg, 100000);
}

// Playback path only. Slave mode: the ESP32 provides all clocks.
static bool initCodec() {
  bool ok = true;

  ok &= wr(0x00, 0x80);            // reset
  delay(20);
  ok &= wr(0x00, 0x00);

  ok &= wr(0x01, 0x58);            // power down while configuring
  ok &= wr(0x02, 0xF3);
  ok &= wr(0x08, 0x00);            // SLAVE mode
  ok &= wr(0x03, 0xFF);            // ADC off - see the note at the top
  ok &= wr(0x04, 0x3C);            // DAC power, outputs enabled

  ok &= wr(0x00, 0x05);            // chip control
  ok &= wr(0x01, 0x40);            // analogue supply on

  ok &= wr(0x17, 0x18);            // DAC: I2S, 16 bit
  ok &= wr(0x18, 0x02);            // MCLK / LRCK = 256
  ok &= wr(0x1A, 0x00);            // digital volume L (0 = max)
  ok &= wr(0x1B, 0x00);            // digital volume R

  ok &= wr(0x26, 0x00);            // mixer
  ok &= wr(0x27, 0xB8);            // LDAC -> left out
  ok &= wr(0x2A, 0xB8);            // RDAC -> right out
  ok &= wr(0x2E, outVolume);       // LOUT1 analogue volume
  ok &= wr(0x2F, outVolume);       // ROUT1

  ok &= wr(0x02, 0x00);            // power the DAC up

  // A write to a bus with nothing listening still "succeeds", so
  // read one back and compare before believing any of it.
  uint8_t check = rd(0x2E);
  Serial.printf("[codec] 0x2E reads 0x%02X (wrote 0x%02X)\n", check, outVolume);
  return ok && (check == outVolume);
}

// ------------------------------------------------------------
void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  delay(500);

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextDatum(top_center);
  M5.Display.setTextColor(TFT_CYAN, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.drawString("ES8388 test", M5.Display.width() / 2, 6);
  M5.Display.setTextDatum(top_left);

  Serial.println();
  Serial.println("=== step 7: mic config bisect ===");
  Serial.printf("compiled %s %s\n", __DATE__, __TIME__);

  // ---- which board does M5Unified think this is? ----
  //
  // The PlatformIO builds log an I2S port 1 uninstall error that
  // the Arduino IDE build of this same file does not. That points
  // at M5Unified configuring itself differently - and board
  // identity is what drives those choices, including which I2S
  // port the speaker uses.
  //
  // Run this under BOTH toolchains and compare the numbers.
  Serial.printf("[id] M5.getBoard() = %d\n", (int)M5.getBoard());
  Serial.printf("[id] board_M5StackCore2 = %d\n",
                (int)m5::board_t::board_M5StackCore2);

  // Which ARDUINO_* define did the build system set? PlatformIO's
  // "m5stack-core2" and the Arduino IDE's "M5Core2" are not
  // necessarily the same string, and M5Unified reads them.
#ifdef ARDUINO_M5STACK_CORE2
  Serial.println("[id] ARDUINO_M5STACK_CORE2 defined");
#endif
#ifdef ARDUINO_M5STACK_Core2
  Serial.println("[id] ARDUINO_M5STACK_Core2 defined");
#endif
#ifdef ARDUINO_M5Stack_Core_ESP32
  Serial.println("[id] ARDUINO_M5Stack_Core_ESP32 defined");
#endif

  // Release the internal speaker and mic before reconfiguring.
  M5.Speaker.end();
  M5.Mic.end();

  // THE ONE THING BEING TESTED.
  //
  // The assistant firmware configures the microphone here, before
  // setting up the speaker. This bench sketch never did - it only
  // ended the mic. Both share I2S port 0, so configuring the mic
  // may be handing that port to it and leaving the speaker driving
  // nothing.
  //
  // Everything else in this sketch is unchanged from step 6, which
  // produced a tone. So: true and silent means this line is the
  // culprit; true and audible means it is not, and the difference
  // lies elsewhere in the integration.
  if (CONFIGURE_MIC) {
    auto mic = M5.Mic.config();
    mic.sample_rate = SAMPLE_RATE;
    mic.stereo = false;
    M5.Mic.config(mic);
    Serial.println("[test] mic WAS configured");
  } else {
    Serial.println("[test] mic NOT configured (as step 6)");
  }

  if (!initCodec()) {
    say("codec init FAILED", TFT_RED);
    say("(writes ok, readback bad)", TFT_ORANGE);
    return;
  }
  say("codec ok", TFT_GREEN);

  say("codec ok", TFT_GREEN);

  // ---- M5Unified speaker, pointed at the module ----
  // Same peripheral M5Unified always uses, just different pins,
  // so there is no driver conflict to fall foul of.
  {
    auto spk = M5.Speaker.config();
    spk.pin_bck      = PIN_SCLK;    // 19
    spk.pin_ws       = PIN_LRCK;    // 27
    spk.pin_data_out = PIN_DOUT;    // 2
    spk.sample_rate  = SAMPLE_RATE;
    spk.stereo       = true;        // the ES8388 is a stereo codec
    spk.use_dac      = false;
    spk.buzzer       = false;
    spk.magnification = 16;         // unity
    spk.dma_buf_len   = 256;
    spk.dma_buf_count = 8;
    M5.Speaker.config(spk);
  }

  if (!M5.Speaker.begin()) {
    say("speaker begin FAILED", TFT_RED);
    return;
  }

  // ---- MCLK on GPIO0 ----
  //
  // The ES8388 is a slave here and needs a master clock, but
  // M5Unified's speaker config has no pin for one - which is very
  // likely why everything reports fine and nothing comes out.
  //
  // The ESP32 can route its internal I2S0 clock to GPIO0 through
  // CLK_OUT1. This is the same approach ESP32 audio boards
  // carrying this codec use (LyraT, AI-Thinker), and it needs no
  // driver - just two register writes, so it cannot reintroduce
  // the legacy/driver_ng conflict that crashed the earlier
  // attempts.
  //
  // GPIO0 is the boot strapping pin, but this happens well after
  // boot, which is exactly what those boards do too.
  REG_WRITE(PIN_CTRL, 0xFFFFFFF0);
  PIN_FUNC_SELECT(PERIPHS_IO_MUX_GPIO0_U, FUNC_GPIO0_CLK_OUT1);
  say("MCLK -> GPIO0", TFT_GREEN);
  M5.Speaker.setVolume(200);
  say("speaker ok", TFT_GREEN);
  say("A tone  B regs  C vol");

  ready = true;
  status("440Hz");
  M5.Speaker.tone(440.0f, 600);
}

void loop() {
  M5.update();

  // Reading the registers back is the only way to tell a codec
  // that accepted its configuration from one that merely
  // acknowledged the writes.
  if (M5.BtnA.wasPressed() && ready) {
    status("440Hz");
    M5.Speaker.tone(440.0f, 600);
  }

  if (M5.BtnC.wasPressed() && ready) {
    outVolume = (outVolume >= 0x21) ? 0x0C : outVolume + 0x09;
    if (outVolume > 0x21) outVolume = 0x21;
    wr(0x2E, outVolume);
    wr(0x2F, outVolume);
    char b[32];
    snprintf(b, sizeof(b), "codec vol 0x%02X", outVolume);
    status(b);
    M5.Speaker.tone(440.0f, 400);
  }

  if (M5.BtnB.wasPressed()) {
    Serial.println("--- ES8388 registers ---");
    for (uint8_t r = 0; r <= 0x35; r++) {
      Serial.printf("0x%02X: 0x%02X\n", r, rd(r));
    }
    Serial.println("--- end ---");
    status("dumped to serial");
  }

  delay(10);
}
