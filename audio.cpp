// ============================================================
//  audio.cpp - PCM ring, back-pressure, playback servicing
// ============================================================

#include "audio.h"
#include "board.h"
#include "relay.h"
#include <mbedtls/base64.h>

// ------------------------------------------------------------
//  Sizing
// ------------------------------------------------------------
//  2.5MB of PSRAM at 24kHz mono PCM16 is about 54 seconds of
//  speech. The Core2 reports over 4MB free at boot, so this is
//  comfortable, and back-pressure covers anything longer.
// ------------------------------------------------------------
static const size_t RING_BYTES = 2560 * 1024;

// One delta's worth of scratch, decoded before being copied in.
static const size_t SCRATCH_BYTES = 49152;

// ------------------------------------------------------------
//  Back-pressure
// ------------------------------------------------------------
//  When the ring gets this full we stop reading the socket. TCP does
//  the rest: the receive window closes and the relay blocks on its
//  sends, so audio is DELAYED rather than discarded.
//
//  Dropping audio loses it forever. Delaying it does not. Hysteresis
//  stops it oscillating: pause at the high mark, don't resume until
//  it falls back past the low one.
// ------------------------------------------------------------
static const size_t HIGH_WATER = (RING_BYTES * 85) / 100;
static const size_t LOW_WATER  = (RING_BYTES * 65) / 100;

// How much to hand the speaker per call. board.h queues current +
// one, so the runway is about twice this. At 100ms that was ~200ms,
// and any loop iteration slower than that left the speaker dry -
// heard as a seam between blocks. 250ms gives ~500ms of runway.
static size_t feedBlockBytes = 0;     // set from the sample rate
static size_t prebufferBytes = 0;

// If a barge-in cancel is never followed by a new response, don't
// stay muted forever waiting for an event that isn't coming.
static const uint32_t DISCARD_MAX_MS = 4000;

// ------------------------------------------------------------
//  State
// ------------------------------------------------------------
static uint8_t* ring = nullptr;
static uint8_t* scratch = nullptr;
static size_t writePos = 0, readPos = 0, avail = 0;
static uint32_t rate = 24000;

static bool priming = true;
static bool responseEnded = false;
static bool backpressure = false;
static bool discarding = false;
static uint32_t discardSetAtMs = 0;

// Where the most recent reply sits in the ring, so it can be
// replayed without asking upstream again.
static size_t lastStart = 0;
static size_t lastBytes = 0;
static bool   capturing = false;
static bool   waitForComplete = false;

static float level = 0.0f;
static AudioStats stats;
static void (*playbackFinishedCb)() = nullptr;

// ============================================================
//  Setup
// ============================================================
bool audioBegin(uint32_t sampleRate) {
  rate = sampleRate;
  feedBlockBytes = (rate / 4) * sizeof(int16_t);    // 250ms
  prebufferBytes = (rate / 4) * sizeof(int16_t);    // 250ms

  ring = (uint8_t*)ps_malloc(RING_BYTES);
  scratch = (uint8_t*)ps_malloc(SCRATCH_BYTES);
  if (!scratch) scratch = (uint8_t*)malloc(SCRATCH_BYTES);

  if (!ring || !scratch) {
    Serial.printf("[audio] ALLOC FAILED - heap %u, psram %u\n",
                  ESP.getFreeHeap(), ESP.getFreePsram());
    return false;
  }

  Serial.printf("[audio] ring %uKB (%us of speech), feed block %ums\n",
                (unsigned)(RING_BYTES / 1024),
                (unsigned)(RING_BYTES / (rate * sizeof(int16_t))),
                (unsigned)(feedBlockBytes * 1000 / (rate * sizeof(int16_t))));
  return true;
}

void audioOnPlaybackFinished(void (*cb)()) { playbackFinishedCb = cb; }

// ============================================================
//  Feeding
// ============================================================
void audioQueueBase64(const char* b64, size_t len) {
  if (len == 0 || !ring) return;

  // Tail of a response we barged in on - decode nothing, play nothing.
  if (discarding) {
    stats.discarded++;
    static uint32_t lastLogMs = 0;
    if (millis() - lastLogMs > 1000) {
      lastLogMs = millis();
      Serial.printf("[audio] discarding barge-in tail (%u chunks)\n",
                    stats.discarded);
    }
    return;
  }

  // The Core2 shares one I2S peripheral between mic and speaker, so
  // the speaker has to be claimed back before anything can play.
  // Full-duplex boards skip this entirely.
  if (!boardIsFullDuplex()) boardSpeakerBegin();

  size_t maxDecoded = (len / 4) * 3 + 4;
  if (maxDecoded > SCRATCH_BYTES) {
    stats.decodeErrors++;
    Serial.printf("[audio] delta too large: %u > %u\n",
                  (unsigned)maxDecoded, (unsigned)SCRATCH_BYTES);
    return;
  }

  size_t decoded = 0;
  int rc = mbedtls_base64_decode(scratch, SCRATCH_BYTES, &decoded,
                                 (const unsigned char*)b64, len);
  if (rc != 0 || decoded < sizeof(int16_t)) {
    stats.decodeErrors++;
    Serial.printf("[audio] base64 decode failed rc=%d\n", rc);
    return;
  }

  // No blocking here - see the header comment. If the ring really is
  // full despite back-pressure, drop and move on rather than stalling
  // the socket.
  if (avail + decoded > RING_BYTES) {
    stats.dropped++;
    // Rate-limited: a line per dropped chunk at 115200 baud blocks the
    // loop for milliseconds each, so the diagnostic becomes the fault.
    static uint32_t lastLogMs = 0;
    if (millis() - lastLogMs > 1000) {
      lastLogMs = millis();
      Serial.printf("[audio] ring full (%uKB) - dropping (%u total)\n",
                    (unsigned)(avail / 1024), stats.dropped);
    }
    return;
  }

  // Copy in, splitting across the wrap point if needed
  size_t firstPart = RING_BYTES - writePos;
  if (firstPart >= decoded) {
    memcpy(ring + writePos, scratch, decoded);
  } else {
    memcpy(ring + writePos, scratch, firstPart);
    memcpy(ring, scratch + firstPart, decoded - firstPart);
  }
  writePos = (writePos + decoded) % RING_BYTES;
  avail += decoded;
  if (capturing) {
    lastBytes += decoded;
    // If a reply is long enough to lap the ring, the earliest part is
    // already gone - don't offer a replay that would stutter.
    if (lastBytes > RING_BYTES - feedBlockBytes) { lastBytes = 0; capturing = false; }
  }
  if (avail > stats.peakBuffered) stats.peakBuffered = avail;

  // Envelope for the UI, measured while we have the samples anyway.
  // Subsampled - a rough shape is all that's wanted.
  {
    const int16_t* s = (const int16_t*)scratch;
    size_t count = decoded / sizeof(int16_t);
    int32_t peak = 0;
    for (size_t i = 0; i < count; i += 16) {
      int32_t v = s[i]; if (v < 0) v = -v;
      if (v > peak) peak = v;
    }
    float l = (float)peak / 32768.0f * 2.2f;   // speech rarely nears full scale
    if (l > 1.0f) l = 1.0f;
    if (l > level) level = l;                   // fast attack, slow decay
  }
}

void audioResponseEnded()   { responseEnded = true; }

void audioResponseStarted() {
  discarding = false;
  discardSetAtMs = 0;
  responseEnded = false;

  // A new reply begins here; anything replayable is about to be
  // overwritten, so start measuring the new one.
  lastStart = writePos;
  lastBytes = 0;
  capturing = true;
}

void audioSetWaitForComplete(bool w) {
  waitForComplete = w;
  Serial.printf("[audio] playback: %s\n",
                w ? "wait for the complete response"
                  : "stream as it arrives");
}

bool audioCanReplay() { return lastBytes > 0; }

bool audioReplayLast() {
  if (lastBytes == 0 || !ring) return false;

  // Rewind the read cursor over the stored span. Safe because
  // nothing has written since - the next response would have reset
  // lastBytes before overwriting.
  boardSpeakerStop();
  readPos = lastStart;
  avail = lastBytes;
  priming = true;
  responseEnded = true;      // so the finish callback still fires
  level = 0.0f;

  Serial.printf("[audio] replaying %uKB (%.1fs)\n",
                (unsigned)(lastBytes / 1024),
                (float)lastBytes / (float)(rate * sizeof(int16_t)));
  return true;
}

// ============================================================
//  Control
// ============================================================
void audioFlush() {
  boardSpeakerStop();
  capturing = false;
  lastBytes = 0;          // interrupted audio isn't worth replaying
  readPos = writePos = avail = 0;
  priming = true;
  responseEnded = false;
  level = 0.0f;

  // Drop whatever is still in flight for the response we just killed.
  discarding = true;
  discardSetAtMs = millis();
}

bool   audioIsActive() { return avail > 0 || boardSpeakerQueued() > 0; }
size_t audioBuffered() { return avail; }
float  audioLevel()    { return level; }

AudioStats audioGetStats() {
  AudioStats s = stats;
  s.buffered = avail;
  s.backpressure = backpressure;
  return s;
}

void audioResetStats() {
  stats.dropped = stats.underruns = stats.decodeErrors = stats.discarded = 0;
  stats.peakBuffered = 0;
}

// ============================================================
//  Servicing
// ============================================================
void audioService() {
  if (!ring) return;

  level *= 0.90f;   // decay the envelope between chunks

  // ---- back-pressure ----
  bool wasPaused = backpressure;
  if (avail > HIGH_WATER)      backpressure = true;
  else if (avail < LOW_WATER)  backpressure = false;
  if (backpressure != wasPaused) {
    Serial.printf("[audio] back-pressure %s (%uKB buffered)\n",
                  backpressure ? "ON" : "off", (unsigned)(avail / 1024));
    relaySetBackpressure(backpressure);
  }

  // ---- release a stuck discard flag ----
  if (discarding && discardSetAtMs &&
      (millis() - discardSetAtMs > DISCARD_MAX_MS)) {
    Serial.println("[audio] discard flag timed out - releasing");
    discarding = false;
    discardSetAtMs = 0;
  }

  // ---- nothing buffered ----
  if (avail == 0) {
    // The speaker may still be working through blocks already handed
    // to it, so keep checking every pass until it actually falls
    // silent. This must NOT be gated on `priming`: the first pass
    // after the buffer empties finds the speaker still playing and
    // sets priming, so gating would mean the finish is never noticed.
    if (boardSpeakerQueued() == 0) {
      if (responseEnded) {
        responseEnded = false;
        level = 0.0f;
        if (playbackFinishedCb) playbackFinishedCb();
      } else if (!priming && !waitForComplete) {
        stats.underruns++;   // still expecting audio, nothing buffered
      }
    }
    priming = true;
    return;
  }

  // ---- decide whether to start ----
  if (priming) {
    if (waitForComplete) {
      // Hold everything until upstream says the response is done.
      // Half a reply played smoothly beats a whole one played in
      // pieces, and this device cannot guarantee the pieces.
      if (!responseEnded) return;
    } else if (avail < prebufferBytes) {
      return;
    }
    priming = false;
  }

  // ---- top the speaker up as far as it will take ----
  while (avail > 0 && boardSpeakerQueued() < 2) {
    size_t block = feedBlockBytes;
    if (block > avail) block = avail;
    size_t toEnd = RING_BYTES - readPos;
    if (block > toEnd) block = toEnd;   // playRaw needs a contiguous span
    block &= ~(size_t)1;                // keep 16-bit alignment
    if (block == 0) break;

    // NOTE: board playback does not copy - it plays from this pointer
    // asynchronously. Safe only because the ring is ~54 seconds long,
    // so the writer cannot lap round to a block still being played.
    if (!boardSpeakerPlay((const int16_t*)(ring + readPos),
                          block / sizeof(int16_t), rate)) {
      break;   // speaker busy after all; retry next iteration
    }

    readPos = (readPos + block) % RING_BYTES;
    avail -= block;
  }
}
