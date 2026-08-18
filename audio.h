#pragma once
// ============================================================
//  audio.h - decoded PCM buffering and playback
// ============================================================
//  Sits between the relay (which delivers base64 audio faster than
//  real time) and the speaker (which consumes it at exactly real
//  time). Everything here is board-independent; the actual sound
//  comes out through board.h.
//
//  THE CENTRAL FACT: OpenAI generates speech FASTER THAN REAL TIME.
//  A 50-second reply can arrive over the wire in a few seconds. The
//  buffer therefore has to be sized for a whole response, not for
//  network jitter. An undersized buffer fills, discards the
//  overflow, and that lost audio is heard as chunks missing from
//  the middle of sentences.
// ============================================================

#include <Arduino.h>

struct AudioStats {
  uint32_t dropped   = 0;   // chunks discarded because the ring was full
  uint32_t underruns = 0;   // speaker ran dry while audio was still expected
  uint32_t decodeErrors = 0;
  uint32_t discarded = 0;   // chunks dropped by the barge-in flag
  size_t   buffered  = 0;   // bytes currently queued
  size_t   peakBuffered = 0;
  bool     backpressure = false;
};

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
bool audioBegin(uint32_t sampleRate);   // allocates the PSRAM ring

// Called when the buffer drains AND upstream has finished - i.e. the
// reply has genuinely finished playing, which is later than
// response.done and is what the UI should react to.
void audioOnPlaybackFinished(void (*cb)());

// ------------------------------------------------------------
//  Feeding
// ------------------------------------------------------------
//  Called straight from the relay's audio callback. NEVER blocks:
//  this runs inside the WebSocket read path, and waiting here stops
//  us reading the very frames we are waiting for.
// ------------------------------------------------------------
void audioQueueBase64(const char* b64, size_t len);

// Upstream says the response is complete. Playback continues until
// the ring drains - seconds of audio may still be buffered locally.
void audioResponseEnded();

// A new response has started; clears the barge-in discard flag.
void audioResponseStarted();

// ------------------------------------------------------------
//  Servicing - call every loop iteration
// ------------------------------------------------------------
void audioService();

// ------------------------------------------------------------
//  Control
// ------------------------------------------------------------
//  Stop dead and throw away what's buffered. Used for barge-in and
//  when starting a new turn. Also sets a discard flag so the tail of
//  the cancelled response doesn't play over the new one - cleared by
//  audioResponseStarted(), or by a timeout if that never arrives.
// ------------------------------------------------------------
void audioFlush();

// ------------------------------------------------------------
//  Replay
// ------------------------------------------------------------
//  Play the previous reply again from the ring. Costs nothing
//  upstream - no tokens, no round trip, no wait - because the
//  audio is still in PSRAM where it was decoded.
//
//  Only valid until the next response starts overwriting it, so
//  audioCanReplay() tells you whether the bytes are still intact.
// ------------------------------------------------------------
// ------------------------------------------------------------
//  Playback timing
// ------------------------------------------------------------
//  waitForComplete = true holds a reply until the WHOLE thing has
//  arrived, then plays it in one go.
//
//  Needed on boards that feed I2S from loop(), because every stall
//  in the main loop is a gap in the sound. The Core2 doesn't need
//  it: M5Unified runs its speaker feed as a separate task pinned
//  to the other core, so playback is immune to whatever loop() is
//  doing. Feeding from loop() is not.
//
//  It also removes the tool-call gap for free: a search pauses the
//  audio stream mid-response, and streaming playback runs dry
//  waiting. Playing only complete responses cannot.
//
//  The cost is latency - you wait for the reply to finish
//  generating before it starts speaking. That is the trade.
// ------------------------------------------------------------
void audioSetWaitForComplete(bool waitForComplete);

bool audioCanReplay();
bool audioReplayLast();

bool   audioIsActive();     // buffered audio or speaker still playing
size_t audioBuffered();

// Smoothed 0..1 envelope of what is currently playing, for the orb
// and LED bar. Free - it is measured while decoding anyway.
float audioLevel();

AudioStats audioGetStats();
void audioResetStats();
