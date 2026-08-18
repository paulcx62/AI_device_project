// ============================================================
//  conversation.cpp - capture, streaming, turn state machine
// ============================================================

#include "conversation.h"
#include "board.h"
#include "relay.h"
#include "audio.h"
#include <mbedtls/base64.h>

// ============================================================
//  Configuration
// ============================================================
const bool SERVER_VAD_MODE = true;      // must match the relay

// How much audio to capture and send per frame.
//   Lower  -> snappier, more frames/sec, more TLS + JSON overhead
//   Higher -> less overhead, more lag before audio starts moving
// Below ~80ms the per-frame cost starts to dominate on this chip.
static const uint16_t CHUNK_MS = 250;
//  At 24kHz this makes each outgoing frame ~15.7KB of base64, which
//  LOOKS like it breaches arduinoWebSockets' 15KB limit. It does not:
//  WEBSOCKETS_MAX_DATA_SIZE governs RECEIVED message assembly, not
//  transmission, and the original Core2 firmware streamed at exactly
//  this size without trouble. Incoming frames are the ones that must
//  stay small, which is why the relay splits audio deltas.

// ---- Continuous conversation ----
static const bool CONVERSATION_MODE_ENABLED = true;

// Gap between a reply finishing and the mic reopening. The speaker's
// last samples must actually stop before a shared-I2S mic claims the
// peripheral - and reopening instantly feels unnervingly eager.
static const uint32_t RESUME_DELAY_MS = 350;

// Mic open in conversation mode with nothing said for this long ->
// drop out. Otherwise walking away leaves the device listening
// forever, uploading room noise and keeping the screen awake.
static const uint32_t CONVERSATION_IDLE_MS = 15000;

// ---- Barge-in ----
//  Only possible where the wake-word hardware has its OWN microphone
//  (the ASR module does). A board whose mic shares I2S with the
//  speaker physically cannot listen while playing.
static const bool BARGE_IN_ENABLED = true;

// ---- Local silence detection (only when SERVER_VAD_MODE is false) ----
//  Detects SILENCE, not completion: pause long enough mid-sentence
//  and it sends early. Server-side semantic_vad is the better
//  detector, which is why this stands down when that is in use.
static const bool     AUTO_SEND_ON_SILENCE = true;
static const int16_t  SPEECH_LEVEL   = 1200;   // peak sample counting as speech
static const uint32_t SILENCE_HOLD_MS = 1200;  // quiet for this long -> send
static const uint32_t MIN_RECORD_MS   = 600;   // too soon to judge before this
static const uint32_t NO_SPEECH_MS    = 8000;  // nothing at all -> cancel

// Runaway guard: never stream indefinitely and run up a bill.
static const uint32_t MAX_RECORD_MS = 60000;

static const bool DEBUG_MIC_LEVEL = true;

// ============================================================
//  State
// ============================================================
static ConvState state = CONV_IDLE;
static void (*stateCb)(ConvState) = nullptr;

static uint32_t rate = 24000;
static size_t chunkSamples = 0, chunkBytes = 0;
static int16_t* micBuf = nullptr;
static char* sendBuf = nullptr;
static size_t sendBufCap = 0;

static bool conversationMode = false;
static uint32_t resumeAtMs = 0;
static uint32_t recordStartedMs = 0;
static uint32_t lastLoudMs = 0;
static bool heardSpeech = false;
static float micLevel = 0.0f;

// A tool-using turn produces TWO responses: a short spoken
// acknowledgement plus the call, then the real answer. The first
// response.done must not be treated as the end of the turn.
static bool toolCallPending = false;
static uint32_t toolCallAtMs = 0;
static const uint32_t TOOL_CALL_MAX_WAIT_MS = 25000;

static const char* PREFIX = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
static size_t PREFIX_LEN = 0;

// ============================================================
//  Helpers
// ============================================================
static void setState(ConvState s) {
  if (state == s) return;
  state = s;
  if (stateCb) stateCb(s);
}

static void openMic() {
  resumeAtMs = 0;
  recordStartedMs = millis();
  lastLoudMs = millis();
  heardSpeech = false;
  toolCallPending = false;

  // The Core2 shares one I2S peripheral between mic and speaker, so
  // the mic has to be claimed. Full-duplex boards leave both running.
  if (!boardIsFullDuplex()) boardMicBegin();
  else boardMicBegin();

  boardHaptic(1);
  setState(CONV_LISTENING);
  Serial.println("[conv] mic open");
}

// Ends capture WITHOUT sending anything. Used when the SERVER has
// already committed the buffer itself - our own commit would be a
// second turn boundary on top of the server's.
//
// NOT for a manual stop: see closeMicAndSend().
static void closeMicServerControlled() {
  if (state != CONV_LISTENING) return;
  if (!boardIsFullDuplex()) boardSpeakerBegin();   // release I2S for playback
  boardHaptic(2);
  setState(CONV_THINKING);
  Serial.printf("[conv] server ended the turn after %lums\n",
                (unsigned long)(millis() - recordStartedMs));
}

// Ends capture and sends the turn ourselves.
static void closeMicAndSend() {
  if (state != CONV_LISTENING) return;

  if (SERVER_VAD_MODE) {
    // A MANUAL stop has to force the boundary, even under server VAD.
    //
    // Semantic VAD decides you have finished by hearing the silence
    // AFTER your speech. If we simply stop streaming, that silence
    // never arrives and the server waits indefinitely for audio that
    // is not coming - the turn just hangs with no response.
    //
    // So we commit and ask for a response ourselves. The server has
    // nothing further to detect, so this cannot race with its own
    // VAD firing afterwards.
    if (!boardIsFullDuplex()) boardSpeakerBegin();
    boardHaptic(2);
    setState(CONV_THINKING);
    Serial.printf("[conv] manual stop after %lums - forcing the turn\n",
                  (unsigned long)(millis() - recordStartedMs));

    relayCommitAudio();
    relayRequestResponse();
    return;
  }

  if (!boardIsFullDuplex()) boardSpeakerBegin();
  boardHaptic(2);
  setState(CONV_THINKING);
  Serial.printf("[conv] sending after %lums\n",
                (unsigned long)(millis() - recordStartedMs));

  relayCommitAudio();
  relayRequestResponse();
}

// Abandons a turn without sending. Committing a near-empty buffer
// just earns an API error.
static void cancelTurn(const char* reason) {
  if (state == CONV_LISTENING) {
    if (!boardIsFullDuplex()) boardSpeakerBegin();
    relayClearAudioBuffer();
  }
  setState(CONV_IDLE);
  Serial.printf("[conv] turn cancelled (%s)\n", reason);
}

static void enterConversationMode() {
  if (!CONVERSATION_MODE_ENABLED || conversationMode) return;
  conversationMode = true;
  Serial.println("[conv] conversation mode ON");
}

static void exitConversationMode(const char* reason) {
  if (!conversationMode) return;
  conversationMode = false;
  resumeAtMs = 0;
  Serial.printf("[conv] conversation mode OFF (%s)\n", reason);
}

// ============================================================
//  Setup
// ============================================================
bool conversationBegin(uint32_t sampleRate) {
  rate = sampleRate;
  chunkSamples = (rate * CHUNK_MS) / 1000;
  chunkBytes = chunkSamples * sizeof(int16_t);
  PREFIX_LEN = strlen(PREFIX);

  micBuf = (int16_t*)ps_malloc(chunkBytes);
  if (!micBuf) micBuf = (int16_t*)malloc(chunkBytes);

  // base64 is 4 out per 3 in, plus the JSON wrapper. Allocated once
  // at boot: building this per frame would churn the heap several
  // times a second for the life of a session.
  sendBufCap = 4 * ((chunkBytes + 2) / 3) + PREFIX_LEN + 16;
  sendBuf = (char*)ps_malloc(sendBufCap);
  if (!sendBuf) sendBuf = (char*)malloc(sendBufCap);

  if (!micBuf || !sendBuf) {
    Serial.println("[conv] ALLOC FAILED");
    return false;
  }

  Serial.printf("[conv] %ums chunks (%u samples), send buffer %uKB, "
                "turn boundaries owned by %s\n",
                CHUNK_MS, (unsigned)chunkSamples,
                (unsigned)(sendBufCap / 1024),
                SERVER_VAD_MODE ? "relay" : "device");
  return true;
}

void conversationOnStateChange(void (*cb)(ConvState)) { stateCb = cb; }
ConvState conversationState() { return state; }
bool conversationModeActive() { return conversationMode; }
float conversationMicLevel() { return micLevel; }

// ============================================================
//  Capture
// ============================================================
static void captureAndStream() {
  if (!boardMicRead(micBuf, chunkSamples)) return;

  // Peak level: drives silence detection and the orb. Subsampled -
  // a rough envelope is all that's needed, and this is on the hot path.
  int32_t peak = 0;
  for (size_t i = 0; i < chunkSamples; i += 8) {
    int32_t v = micBuf[i]; if (v < 0) v = -v;
    if (v > peak) peak = v;
  }
  if (peak > SPEECH_LEVEL) { heardSpeech = true; lastLoudMs = millis(); }

  float l = (float)peak / 32768.0f * 2.2f;
  if (l > 1.0f) l = 1.0f;
  if (l > micLevel) micLevel = l;

  if (DEBUG_MIC_LEVEL) {
    static uint32_t lastLog = 0;
    if (millis() - lastLog > 250) {
      lastLog = millis();
      Serial.printf("[mic] peak=%ld %s\n", (long)peak,
                    peak > SPEECH_LEVEL ? "SPEECH" : "quiet");
    }
  }

  // Build the frame straight into the preallocated buffer
  memcpy(sendBuf, PREFIX, PREFIX_LEN);
  size_t encoded = 0;
  int rc = mbedtls_base64_encode((unsigned char*)(sendBuf + PREFIX_LEN),
                                 sendBufCap - PREFIX_LEN - 3, &encoded,
                                 (const unsigned char*)micBuf, chunkBytes);
  if (rc != 0 || encoded == 0) {
    Serial.printf("[conv] base64 encode failed rc=%d\n", rc);
    return;                       // never send a malformed frame
  }

  size_t pos = PREFIX_LEN + encoded;
  sendBuf[pos++] = '"';
  sendBuf[pos++] = '}';
  sendBuf[pos] = '\0';
  relaySendText(sendBuf, pos);
}

// ============================================================
//  Input
// ============================================================
void conversationTrigger() {
  if (!relaySessionReady()) {
    Serial.println("[conv] session not ready - ignoring");
    return;
  }

  switch (state) {
    case CONV_LISTENING:
      // Already capturing. With server VAD the server decides when
      // the turn ends, so a trigger just stops us streaming.
      closeMicAndSend();
      return;

    case CONV_SPEAKING:
      if (!BARGE_IN_ENABLED) {
        Serial.println("[conv] speaking, barge-in disabled - ignoring");
        return;
      }
      // Kill the reply: silence the speaker, bin what's buffered, and
      // tell the relay to stop generating - otherwise it keeps
      // streaming audio we've already decided not to play.
      Serial.println("[conv] barge-in");
      audioFlush();
      relayCancelResponse();
      enterConversationMode();
      openMic();
      return;

    case CONV_THINKING:
      Serial.println("[conv] waiting for a reply - ignoring");
      return;

    case CONV_IDLE:
    default:
      enterConversationMode();
      openMic();
      return;
  }
}

void conversationStop() {
  if (state == CONV_SPEAKING) {
    audioFlush();
    relayCancelResponse();
  }
  if (state == CONV_LISTENING) cancelTurn("stopped");
  exitConversationMode("stop requested");
  setState(CONV_IDLE);
  boardHaptic(1);
}

// ============================================================
//  Relay hooks
// ============================================================
void conversationOnSpeechStopped() {
  // Server VAD decided the user finished. Stop streaming at once - if
  // the mic stays open we keep uploading into a reply that is about to
  // play, and on half-duplex hardware both directions fight over I2S.
  if (SERVER_VAD_MODE) closeMicServerControlled();
}

void conversationOnResponseCreated() {
  toolCallPending = false;
  audioResponseStarted();
  setState(CONV_SPEAKING);
}

void conversationOnResponseDone(bool hadToolCall) {
  if (hadToolCall) {
    // Not the end of the turn - the relay is running a tool and a
    // second response carries the actual answer.
    toolCallPending = true;
    toolCallAtMs = millis();
    Serial.println("[conv] tool call - holding for the follow-up");
    return;
  }
  // Upstream has finished sending, but seconds of audio may still be
  // buffered locally. The audio layer decides when it has finished.
  audioResponseEnded();
}

void conversationOnPlaybackFinished() {
  if (conversationMode) {
    // Hand straight back to the user, after a beat.
    resumeAtMs = millis() + RESUME_DELAY_MS;
    setState(CONV_IDLE);
    Serial.println("[conv] your turn");
  } else {
    setState(CONV_IDLE);
  }
}

void conversationOnDisconnected() {
  if (state == CONV_LISTENING && !boardIsFullDuplex()) boardSpeakerBegin();
  exitConversationMode("disconnected");
  audioFlush();
  setState(CONV_IDLE);
}

// ============================================================
//  Main loop
// ============================================================
void conversationLoop() {
  micLevel *= 0.90f;    // decay between chunks

  // ---- scheduled reopen ----
  if (resumeAtMs && millis() >= resumeAtMs) {
    resumeAtMs = 0;
    if (conversationMode && relaySessionReady()) openMic();
  }

  // ---- tool call that never produced its follow-up ----
  if (toolCallPending && (millis() - toolCallAtMs > TOOL_CALL_MAX_WAIT_MS)) {
    Serial.println("[conv] follow-up never arrived - resuming");
    toolCallPending = false;
    audioResponseEnded();
  }

  if (state != CONV_LISTENING) return;

  captureAndStream();

  uint32_t recordedFor = millis() - recordStartedMs;

  // ---- conversation mode: nothing being said ----
  if (conversationMode && !heardSpeech && recordedFor > CONVERSATION_IDLE_MS) {
    exitConversationMode("nothing said");
    cancelTurn("silent room");
    return;
  }

  // ---- local silence detection (device-owned turns only) ----
  if (!SERVER_VAD_MODE && AUTO_SEND_ON_SILENCE && recordedFor > MIN_RECORD_MS) {
    if (!heardSpeech) {
      if (recordedFor > NO_SPEECH_MS) { cancelTurn("no speech"); return; }
    } else if (millis() - lastLoudMs > SILENCE_HOLD_MS) {
      Serial.println("[conv] silence - sending");
      closeMicAndSend();
      return;
    }
  }

  // ---- runaway guard ----
  if (recordedFor > MAX_RECORD_MS) {
    Serial.println("[conv] max duration reached");
    closeMicAndSend();
  }
}
