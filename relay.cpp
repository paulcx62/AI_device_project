// ============================================================
//  relay.cpp - WiFi + WebSocket link to the Replit relay
// ============================================================

#include "relay.h"
#include "board.h"
#include "json_scan.h"
#include "secrets.h"
#include "provisioning.h"

#include <WiFi.h>
#include <WebSocketsClient.h>

static WebSocketsClient ws;
static RelayHandlers cb;

static bool connected = false;
static bool sessionReady = false;
static bool backpressure = false;
static void (*pumpFn)() = nullptr;
static uint32_t connectedAtMs = 0;

// If the relay never forwards session.updated - event renamed, relay
// bug, upstream config rejected - don't leave the device mute forever.
static const uint32_t SESSION_READY_TIMEOUT_MS = 8000;

// arduinoWebSockets processes roughly one frame per loop() call. The
// relay splits audio into several frames per delta, so draining a few
// per iteration stops a backlog forming.
static const uint8_t DRAIN_PER_LOOP = 4;

// ============================================================
//  WiFi
// ============================================================
bool relayBeginWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);

  // Disable modem sleep. By default the radio powers down between
  // beacons and periodically delays packets by tens of ms - harmless
  // for web requests, audible in a continuous audio stream.
  WiFi.setSleep(false);

  // Credentials come from provisioning, not from a header.
  WiFi.begin(provisionSsid(), provisionPassword());

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start > 20000) {
      Serial.printf("[wifi] timed out, status=%d\n", WiFi.status());
      return false;
    }
    delay(250);
  }
  Serial.printf("[wifi] connected, IP %s, RSSI %d\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  return true;
}

bool relayWiFiConnected() { return WiFi.status() == WL_CONNECTED; }
int  relayWiFiRssi()      { return WiFi.RSSI(); }
String relayLocalIp()     { return WiFi.localIP().toString(); }

// ============================================================
//  device.hello
// ============================================================
//  Sent as soon as the socket opens, before anything else. Tells the
//  relay what it is talking to so it can:
//    - expose only the tools this hardware can honour (no point
//      offering set_leds to a board with no lights - the model would
//      call it and be told it succeeded)
//    - pick a prompt fragment for the role: an ambient table-top
//      device and a pocket device want different behaviour from the
//      same assistant
//    - tag logs and memory rows by device
// ============================================================
static void sendDeviceHello() {
  char msg[256];
  int n = snprintf(msg, sizeof(msg),
                   "{\"type\":\"device.hello\","
                   "\"device\":\"%s\",\"role\":\"%s\",\"caps\":\"%s\","
                   "\"fw\":\"%s\"}",
                   boardName(), boardRole(),
                   boardCapsString().c_str(), __DATE__);
  if (n <= 0 || (size_t)n >= sizeof(msg)) {
    Serial.println("[relay] hello packet too long - not sent");
    return;
  }
  ws.sendTXT(msg, n);
  Serial.printf("[relay] -> %s\n", msg);
}

// ============================================================
//  Incoming events
// ============================================================
static void handleEvent(const char* payload, size_t length) {
  const char* type = nullptr;
  size_t typeLen = 0;
  if (!jsonFindString(payload, length, "type", &type, &typeLen)) return;

  // ---- audio first: it is by far the most frequent ----
  if (jsonSpanIs(type, typeLen, "response.output_audio.delta")) {
    const char* b64 = nullptr; size_t b64Len = 0;
    if (cb.onAudioDelta &&
        jsonFindString(payload, length, "delta", &b64, &b64Len)) {
      cb.onAudioDelta(b64, b64Len);
    }
    return;
  }

  if (jsonSpanIs(type, typeLen, "response.output_audio_transcript.delta")) {
    const char* txt = nullptr; size_t txtLen = 0;
    if (cb.onTranscript &&
        jsonFindString(payload, length, "delta", &txt, &txtLen)) {
      cb.onTranscript(txt, txtLen);
    }
    return;
  }

  if (jsonSpanIs(type, typeLen, "session.updated") ||
      jsonSpanIs(type, typeLen, "session.created")) {
    if (!sessionReady) {
      sessionReady = true;
      Serial.println("[relay] session configured - ready");
      if (cb.onSessionReady) cb.onSessionReady();
    }
    return;
  }

  if (jsonSpanIs(type, typeLen, "response.created")) {
    if (cb.onResponseCreated) cb.onResponseCreated();
    return;
  }

  if (jsonSpanIs(type, typeLen, "response.done")) {
    // A tool-using turn produces TWO responses: the first is a short
    // spoken acknowledgement plus the function call, then the relay
    // runs the tool and requests a second response with the real
    // answer. That first response.done looks exactly like the end of
    // a turn, so spot the call and tell the caller not to treat it
    // as one.
    bool hadToolCall = jsonContains(payload, length, "\"type\":\"function_call\"");
    if (cb.onResponseDone) cb.onResponseDone(hadToolCall);
    return;
  }

  // Server VAD closed the turn. Both events mean the same thing to
  // us; whichever arrives first wins.
  if (jsonSpanIs(type, typeLen, "input_audio_buffer.speech_stopped") ||
      jsonSpanIs(type, typeLen, "input_audio_buffer.committed")) {
    if (cb.onSpeechStopped) cb.onSpeechStopped();
    return;
  }

  if (jsonSpanIs(type, typeLen, "device.data")) {
    const char* what = nullptr; size_t whatLen = 0;
    if (cb.onDeviceData &&
        jsonFindString(payload, length, "what", &what, &whatLen)) {
      cb.onDeviceData(what, whatLen, payload, length);
    }
    return;
  }

  if (jsonSpanIs(type, typeLen, "device.command")) {
    const char* c = nullptr; size_t cLen = 0;
    const char* v = nullptr; size_t vLen = 0;
    if (cb.onDeviceCommand &&
        jsonFindString(payload, length, "cmd", &c, &cLen) &&
        jsonFindString(payload, length, "value", &v, &vLen)) {
      cb.onDeviceCommand(c, cLen, v, vLen);
    }
    return;
  }

  if (jsonSpanIs(type, typeLen, "error")) {
    Serial.printf("[relay] API error: %.*s\n", (int)length, payload);
    if (cb.onError) cb.onError(payload, length);
    return;
  }
}

static void wsEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      connected = true;
      connectedAtMs = millis();
      sessionReady = false;
      Serial.println("[relay] connected");
      sendDeviceHello();
      if (cb.onConnected) cb.onConnected();
      break;

    case WStype_DISCONNECTED:
      connected = false;
      sessionReady = false;
      connectedAtMs = 0;
      Serial.println("[relay] disconnected");
      if (cb.onDisconnected) cb.onDisconnected();
      break;

    case WStype_TEXT:
      handleEvent((const char*)payload, length);
      break;

    case WStype_ERROR:
      Serial.println("[relay] websocket error");
      break;

    default:
      break;
  }
}

// ============================================================
//  Lifecycle
// ============================================================
void relayBegin(const RelayHandlers& handlers) {
  cb = handlers;

  // The token goes in the query string so the relay can reject unknown
  // clients before opening an upstream connection to OpenAI on our behalf.
  String path = String(RELAY_PATH) + "?token=" + provisionToken();
  ws.beginSSL(RELAY_HOST, RELAY_PORT, path.c_str());
  ws.onEvent(wsEvent);
  ws.setReconnectInterval(3000);

  Serial.printf("[relay] connecting to wss://%s:%u%s\n",
                RELAY_HOST, RELAY_PORT, RELAY_PATH);
}

void relayLoop() {
  // While back-pressure is on we deliberately do not read. Unread
  // bytes stay in TCP buffers and the relay blocks on its sends.
  if (!backpressure) {
    for (uint8_t i = 0; i < DRAIN_PER_LOOP; i++) {
      ws.loop();
      if (pumpFn) pumpFn();   // keep the speaker fed between reads
    }
  } else {
    ws.loop();   // one call keeps the connection serviced
    if (pumpFn) pumpFn();
  }

  // Fallback: if session.updated never arrives, proceed anyway rather
  // than sitting mute with no explanation.
  if (connected && !sessionReady && connectedAtMs &&
      (millis() - connectedAtMs > SESSION_READY_TIMEOUT_MS)) {
    Serial.println("[relay] no session.updated received - proceeding anyway");
    sessionReady = true;
    if (cb.onSessionReady) cb.onSessionReady();
  }
}

bool relayConnected()    { return connected; }
bool relaySessionReady() { return sessionReady; }
void relaySetBackpressure(bool paused) { backpressure = paused; }
void relaySetPump(void (*pump)()) { pumpFn = pump; }

// ============================================================
//  Sending
// ============================================================
bool relaySendText(const char* json) {
  if (!connected) return false;
  return ws.sendTXT(json);
}

bool relaySendText(const char* json, size_t len) {
  if (!connected) return false;
  return ws.sendTXT(json, len);
}

bool relayCommitAudio() {
  return relaySendText("{\"type\":\"input_audio_buffer.commit\"}");
}

bool relayRequestResponse() {
  // Deliberately bare - NO output_modalities.
  //
  // The relay owns session configuration, and what "a response" means
  // depends on the voice provider it is set to. On the OpenAI path the
  // session is audio; on the ElevenLabs path it is TEXT, because the
  // relay synthesises the speech itself and forwards it as audio
  // deltas. A device that demands ["audio"] contradicts the latter and
  // gets overridden every turn ("Device requested invalid response
  // modalities - forcing session's configured modality").
  //
  // Asking without specifying keeps the device provider-agnostic: the
  // firmware never needs changing if the relay switches voice.
  return relaySendText("{\"type\":\"response.create\"}");
}

bool relayCancelResponse() {
  return relaySendText("{\"type\":\"response.cancel\"}");
}

bool relayRequestData(const char* what) {
  if (!connected) {
    Serial.println("[relay] not connected - request dropped");
    return false;
  }
  char msg[96];
  int n = snprintf(msg, sizeof(msg),
                   "{\"type\":\"device.request\",\"what\":\"%s\"}", what);
  if (n <= 0 || (size_t)n >= sizeof(msg)) return false;
  Serial.printf("[relay] -> request %s\n", what);
  return ws.sendTXT(msg, n);
}

bool relayClearAudioBuffer() {
  return relaySendText("{\"type\":\"input_audio_buffer.clear\"}");
}

bool relaySendPrompt(const char* text) {
  if (!connected) return false;

  char msg[512];
  int n = snprintf(msg, sizeof(msg),
                   "{\"type\":\"conversation.item.create\","
                   "\"item\":{\"type\":\"message\",\"role\":\"user\","
                   "\"content\":[{\"type\":\"input_text\",\"text\":\"%s\"}]}}",
                   text);
  if (n <= 0 || (size_t)n >= sizeof(msg)) {
    Serial.println("[relay] prompt too long");
    return false;
  }

  Serial.printf("[relay] -> prompt: %s\n", text);
  if (!ws.sendTXT(msg, n)) return false;

  // Creating the item does not generate anything on its own - the
  // response has to be requested separately.
  return relayRequestResponse();
}
