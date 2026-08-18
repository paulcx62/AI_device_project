#pragma once
// ============================================================
//  timer.h - countdown timer
// ============================================================
//  Runs ON THE DEVICE, not the relay. A timer that stops working
//  when the network hiccups is not much of a timer, and the
//  device already has everything it needs: a clock, a speaker and
//  a screen. The relay only ever says "start one".
//
//  Driven by millis() rather than the RTC: it needs to keep
//  counting correctly even if the clock is re-synced mid-run.
// ============================================================

#include <Arduino.h>

void timerBegin();

// seconds > 0 starts or replaces the timer; 0 cancels it.
// label is optional and shown while it runs and when it fires.
void timerStart(uint32_t seconds, const char* label);
void timerCancel();

bool timerActive();          // counting down
bool timerAlarming();        // finished and still ringing
uint32_t timerRemaining();   // seconds left, 0 when not running
const char* timerLabel();

// Silence a ringing timer. Any touch or button press should do
// this - a device that will not stop beeping is worse than one
// that never beeped.
void timerDismiss();

// Call every loop: counts down, fires, and re-beeps while ringing.
void timerLoop();

// "04:32" into the caller's buffer, for the status line.
void timerFormat(char* out, size_t len);
