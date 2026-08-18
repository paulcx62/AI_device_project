#pragma once
// ============================================================
//  relay.h - the device's link to the Replit relay
// ============================================================
//  The device never talks to OpenAI directly. The relay holds the
//  API key, the system prompt, the memory layer and the tools; the
//  device is a microphone, a speaker, a screen and a button.
//
//  Everything here is board-independent. Nothing in this module
//  knows which device it is running on - it asks board.h.
// ============================================================

#include <Arduino.h>

// ------------------------------------------------------------
//  Events forwarded up from the relay
// ------------------------------------------------------------
//  Set the ones you care about; leave the rest null. Handlers are
//  called from inside relayLoop(), so they must not block - doing
//  so stops us reading the very frames we are waiting for.
// ------------------------------------------------------------
struct RelayHandlers {
  void (*onConnected)()      = nullptr;
  void (*onDisconnected)()   = nullptr;

  // Relay has finished configuring the upstream OpenAI session.
  // Nothing should be sent before this.
  void (*onSessionReady)()   = nullptr;

  // Base64 audio, pointing into the receive buffer - copy it or use
  // it before returning.
  void (*onAudioDelta)(const char* b64, size_t len) = nullptr;

  // Assistant transcript, streamed a few words at a time.
  void (*onTranscript)(const char* text, size_t len) = nullptr;

  void (*onResponseCreated)() = nullptr;

  // hadToolCall is true when the response contained a function_call
  // rather than a finished answer - a second response is coming, so
  // this is NOT the end of the turn.
  void (*onResponseDone)(bool hadToolCall) = nullptr;

  // Server-side VAD decided the user stopped talking.
  void (*onSpeechStopped)() = nullptr;

  // Hardware command from a relay tool call, e.g. cmd="leds" value="red".
  void (*onDeviceCommand)(const char* cmd, size_t cmdLen,
                          const char* value, size_t valueLen) = nullptr;

  // Reply to relayRequestData(). `what` identifies the dataset;
  // the raw payload is passed through so each widget can pull out
  // the fields it wants with jsonFindString.
  void (*onDeviceData)(const char* what, size_t whatLen,
                       const char* payload, size_t len) = nullptr;

  void (*onError)(const char* payload, size_t len) = nullptr;
};

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
bool relayBeginWiFi();               // blocking, with timeout
bool relayWiFiConnected();
int  relayWiFiRssi();
String relayLocalIp();

void relayBegin(const RelayHandlers& handlers);
void relayLoop();                    // call every iteration

bool relayConnected();
bool relaySessionReady();

// ------------------------------------------------------------
//  Back-pressure
// ------------------------------------------------------------
//  When the audio buffer is nearly full, the playback layer calls
//  this with true and we simply STOP reading the socket. TCP then
//  does the work: the receive window closes and the relay blocks on
//  its sends, so audio is delayed rather than discarded.
//
//  Dropping audio loses it forever. Delaying it does not.
// ------------------------------------------------------------
void relaySetBackpressure(bool paused);

// ------------------------------------------------------------
//  Playback pump
// ------------------------------------------------------------
//  Called between each socket read inside relayLoop().
//
//  Reading several frames back to back is necessary to keep up with
//  incoming audio, but decrypting a 12KB TLS frame takes tens of
//  milliseconds. Servicing playback only once per loop() iteration
//  therefore leaves the I2S DMA unfed for the whole burst, and the
//  speaker stutters even with a full buffer and nothing dropped.
//
//  Set this to the audio service function so playback is topped up
//  between reads rather than after all of them.
// ------------------------------------------------------------
void relaySetPump(void (*pump)());

// ------------------------------------------------------------
//  Sending
// ------------------------------------------------------------
bool relaySendText(const char* json);              // NUL-terminated
bool relaySendText(const char* json, size_t len);  // pre-measured

// Turn control. Which of these to use depends on who owns turn
// boundaries - see SERVER_VAD_MODE in the conversation layer.
bool relayCommitAudio();          // input_audio_buffer.commit
bool relayRequestResponse();      // response.create (audio modality)
bool relayCancelResponse();       // response.cancel
bool relayClearAudioBuffer();     // input_audio_buffer.clear

// ------------------------------------------------------------
//  Text prompt - no microphone required
// ------------------------------------------------------------
//  Injects a typed user message and asks for a spoken reply. Used
//  to exercise the audio path before capture exists, and useful
//  afterwards for canned prompts triggered by a button.
//
//  Text is embedded in JSON, so it must not contain quotes or
//  backslashes - keep test prompts plain.
// ------------------------------------------------------------
bool relaySendPrompt(const char* text);

// ------------------------------------------------------------
//  Ask the relay for data
// ------------------------------------------------------------
//  {"type":"device.request","what":"weather"}
//
//  The relay owns the provider and any API keys, so a widget can
//  change service - or location - without the device being
//  reflashed, and no credential ever reaches the firmware.
//
//  The answer arrives on onDeviceData with flat string fields, so
//  the device still needs no JSON parser.
// ------------------------------------------------------------
bool relayRequestData(const char* what);
