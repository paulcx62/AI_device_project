// ============================================================
//  timer.cpp
// ============================================================

#include "timer.h"
#include "board.h"

static bool running = false;
static bool alarming = false;
static uint32_t endsAtMs = 0;
static char label[32] = "";

// Stop ringing on its own eventually. A timer that beeps forever
// in an empty room is a worse failure than one that gives up.
static const uint32_t ALARM_MAX_MS = 120000;
static uint32_t alarmStartedMs = 0;
static uint32_t lastBeepMs = 0;
static const uint32_t BEEP_INTERVAL_MS = 1200;

void timerBegin() {
  running = false;
  alarming = false;
  label[0] = '\0';
}

void timerStart(uint32_t seconds, const char* text) {
  if (seconds == 0) { timerCancel(); return; }

  running = true;
  alarming = false;
  endsAtMs = millis() + seconds * 1000UL;

  if (text && text[0]) {
    strncpy(label, text, sizeof(label) - 1);
    label[sizeof(label) - 1] = '\0';
  } else {
    label[0] = '\0';
  }

  boardHaptic(1);
  Serial.printf("[timer] %us%s%s\n", (unsigned)seconds,
                label[0] ? " - " : "", label);
}

void timerCancel() {
  if (running || alarming) Serial.println("[timer] cancelled");
  running = false;
  alarming = false;
  label[0] = '\0';
}

void timerDismiss() {
  if (!alarming) return;
  alarming = false;
  label[0] = '\0';
  boardHaptic(1);
  Serial.println("[timer] dismissed");
}

bool timerActive()   { return running; }
bool timerAlarming() { return alarming; }
const char* timerLabel() { return label; }

uint32_t timerRemaining() {
  if (!running) return 0;
  uint32_t now = millis();
  if (now >= endsAtMs) return 0;
  return (endsAtMs - now + 999) / 1000;      // round up, so it shows 1 not 0
}

void timerFormat(char* out, size_t len) {
  uint32_t s = timerRemaining();
  snprintf(out, len, "%02u:%02u",
           (unsigned)(s / 60), (unsigned)(s % 60));
}

void timerLoop() {
  if (running && millis() >= endsAtMs) {
    running = false;
    alarming = true;
    alarmStartedMs = millis();
    lastBeepMs = 0;
    Serial.printf("[timer] finished%s%s\n", label[0] ? " - " : "", label);
  }

  if (!alarming) return;

  // Give up rather than ring indefinitely.
  if (millis() - alarmStartedMs > ALARM_MAX_MS) {
    Serial.println("[timer] alarm timed out");
    alarming = false;
    label[0] = '\0';
    return;
  }

  if (millis() - lastBeepMs >= BEEP_INTERVAL_MS) {
    lastBeepMs = millis();
    // Two short beeps reads as an alarm; one reads as a notification.
    boardBeep(1760, 180);
    boardHaptic(2);
  }
}
