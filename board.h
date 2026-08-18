#pragma once
// ============================================================
//  board.h - the only place hardware differences are allowed
// ============================================================
//  Everything above this line (relay protocol, PCM ring, turn
//  state machine, orb rendering) compiles against this interface
//  and never touches M5Unified, an ES8311 driver, or FastLED.
//
//  Adding a device = one new board_*.cpp + one new [env:] block.
//
//  DELIBERATELY SMALL. Only things with genuinely different
//  implementations belong here. Do not add hooks for hardware
//  that doesn't exist yet - an interface invented for a
//  hypothetical third device is how these become unusable.
// ============================================================

#include <Arduino.h>

// ------------------------------------------------------------
//  AUDIO_ONLY_DIAG - diagnostic, normally 0
// ------------------------------------------------------------
//  1 = boot the audio path and NOTHING else. No LED bar, no ASR
//  module, no WiFi, no relay, no conversation layer.
//
//  Worth keeping: it collapses "is the audio broken or is
//  something else interfering" into a single flash, which is what
//  eventually isolated the toolchain as the culprit rather than
//  anything in this code.
// ------------------------------------------------------------
#define AUDIO_ONLY_DIAG 0

// ------------------------------------------------------------
//  Graphics header - MUST be board-conditional
// ------------------------------------------------------------
//  M5GFX bundles its own copy of LovyanGFX. Including the
//  standalone LovyanGFX.hpp alongside M5Unified therefore defines
//  every lgfx::v1 type twice and the build dies in hundreds of
//  "redefinition" errors.
//
//  Both headers provide lgfx::LGFX_Device, which is what this
//  interface exposes - so shared drawing code is identical either
//  way. Only the include differs.
// ------------------------------------------------------------
#ifdef BOARD_CORE2
  #include <M5GFX.h>          // brings LovyanGFX with it
#else
  #include <LovyanGFX.hpp>    // standalone, for non-M5 boards
#endif

// ------------------------------------------------------------
//  Capabilities
// ------------------------------------------------------------
//  Sent to the relay in device.hello so it only exposes tools the
//  device can actually honour. Without this the model would be
//  offered set_leds on a board with no lights, call it, and be
//  told it succeeded.
// ------------------------------------------------------------
enum BoardCap : uint16_t {
  CAP_SCREEN    = 1 << 0,
  CAP_TOUCH     = 1 << 1,
  CAP_AUDIO_IN  = 1 << 2,
  CAP_AUDIO_OUT = 1 << 3,
  CAP_LEDS      = 1 << 4,
  CAP_HAPTICS   = 1 << 5,
  CAP_BATTERY   = 1 << 6,
  CAP_WAKEWORD  = 1 << 7,
  CAP_FULLDUPLEX= 1 << 8,   // can capture while playing (no I2S switching)
  CAP_RTC       = 1 << 9,   // battery-backed clock, survives power loss
};

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
void boardInit();
void boardUpdate();          // call once per loop: buttons, touch, ASR poll

// ------------------------------------------------------------
//  Identity - fed straight into the device.hello packet
// ------------------------------------------------------------
const char* boardName();     // e.g. "tabletop-core2"
const char* boardRole();     // "ambient" | "handheld"
uint16_t    boardCaps();     // bitmask of BoardCap
bool        boardHasCap(BoardCap cap);
String      boardCapsString(); // comma-separated, for the hello packet

// ------------------------------------------------------------
//  Display
// ------------------------------------------------------------
//  Both targets use LovyanGFX - M5GFX is built on it, and the
//  Waveshare panel gets a custom LGFX config. So the orb, layout
//  and status code are genuinely SHARED, not abstracted twice.
// ------------------------------------------------------------
lgfx::LGFX_Device& boardDisplay();
void boardSetBrightness(uint8_t level);   // 0-255
void boardDisplaySleep();
void boardDisplayWake();

// ------------------------------------------------------------
//  Touch
// ------------------------------------------------------------
struct BoardTouch {
  int16_t x = 0;
  int16_t y = 0;
  bool pressed = false;      // held down right now
  bool justPressed = false;  // transitioned to down this update
};
BoardTouch boardTouch();

// ------------------------------------------------------------
//  Light input poll
// ------------------------------------------------------------
//  Reads just the touch controller - no display work, no button
//  scan. Safe to call many times per loop.
//
//  The touch chip does not buffer: it reports a finger only while
//  it is down. Polling once per loop() means a quick tap during a
//  slow iteration (TLS burst, sprite push) begins and ends between
//  polls and is never seen. Calling this from the socket pump as
//  well keeps the sampling rate up during exactly those stretches.
// ------------------------------------------------------------
void boardPollTouch();

// ------------------------------------------------------------
//  Audio
// ------------------------------------------------------------
//  boardIsFullDuplex() matters: the Core2 shares one I2S peripheral
//  between mic and speaker, so shared code must stop capturing
//  before playing. The ES8311 is a full codec and needs no such
//  dance. Shared code branches on this rather than assuming.
// ------------------------------------------------------------
bool boardAudioBegin(uint32_t sampleRate);
bool boardIsFullDuplex();

bool boardMicBegin();                                  // claim input
void boardMicEnd();
bool boardMicRead(int16_t* buffer, size_t samples);    // blocking-ish capture

bool boardSpeakerBegin();                              // claim output
void boardSpeakerEnd();
bool boardSpeakerPlay(const int16_t* samples, size_t count, uint32_t rate);
uint8_t boardSpeakerQueued();   // 0 = idle, 1 = playing, 2 = playing + queued
void boardSpeakerStop();
void boardSetVolume(uint8_t volume);   // 0-255

// ------------------------------------------------------------
//  Optional hardware - no-ops where the capability is absent, so
//  shared code can call them unconditionally.
// ------------------------------------------------------------
void boardHaptic(uint8_t pulses);
void boardSetLeds(uint8_t r, uint8_t g, uint8_t b, float level);
void boardLedsUpdate();

int8_t boardBatteryPercent();   // -1 if unknown
bool   boardIsCharging();

// ------------------------------------------------------------
//  Wake button
// ------------------------------------------------------------
//  Edge-triggered: returns true ONCE per physical press. Which
//  button this is depends on the board - the handheld uses its
//  power button, so BOOT stays free for download mode.
//
//  This is what takes the device in and out of sleep. It matters
//  more than it sounds: a handheld lives in a pocket, and a screen
//  that stays live is both a battery drain and a way to start a
//  conversation by accident.
// ------------------------------------------------------------
bool boardButtonPressed();

// Short beep straight from the board layer. Diagnostic only: it
// exists so main.cpp can retrigger a tone without reaching for
// M5Unified, which would break the rule that nothing above
// board.h touches a vendor library.
void boardTestTone();

// ------------------------------------------------------------
//  Short beep
// ------------------------------------------------------------
//  For alerts that must not go through the relay - the timer, in
//  particular, which has to work whether or not the network is
//  up. Blocking is fine: these are a fraction of a second.
// ------------------------------------------------------------
void boardBeep(uint16_t freqHz, uint16_t ms);

// ------------------------------------------------------------
//  Real-time clock (CAP_RTC only)
// ------------------------------------------------------------
//  Keeps time across power cycles, so the device knows what time
//  it is without asking anything. It still has to be SET from
//  somewhere - the relay supplies that, since the device has no
//  other idea what day it is on first boot.
// ------------------------------------------------------------
bool boardRtcRead(struct tm& out);
bool boardRtcWrite(const struct tm& in);

// ------------------------------------------------------------
//  Wake word (CAP_WAKEWORD only)
// ------------------------------------------------------------
//  Registered by shared code; the board decides how detection
//  happens - an ASR co-processor on the Core2, nothing at all on
//  the handheld.
// ------------------------------------------------------------
typedef void (*BoardWakeHandler)();
void boardWakeWordBegin(BoardWakeHandler onWake, BoardWakeHandler onEnd);
