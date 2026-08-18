#pragma once
// ============================================================
//  clock.h - clockface and stopwatch
// ============================================================
//  The first widget whose data lives on the device rather than the
//  relay: the RTC keeps time across power cycles. The relay is
//  still needed once, to tell it what time it is - a battery-backed
//  clock knows how to keep time, not what time it is.
// ============================================================

#include <Arduino.h>

void clockBegin();

// True when the RTC has a believable time. False after a power loss,
// or on a device that has never been set.
bool clockHasTime();

// Fed from the relay's device.data callback when what == "time".
// Expects epoch seconds already offset for local time.
void clockOnData(const char* payload, size_t len);

// Ask the relay for the time. Only does so if the clock needs it.
void clockRequestTime(bool force);

void clockDraw(int x, int y, int w, int h);

// Force the next draw to repaint the static parts - the face
// outline, hour marks and buttons. Called when the view opens;
// otherwise those are left alone so they don't flicker once a
// second along with the hands.
void clockInvalidate();

// Redraws are cheap but not free: the second hand needs 1Hz, a
// running stopwatch wants ~10Hz, and a stopped one needs nothing.
bool clockNeedsRedraw();

// Touch within the widget's region. Returns true if it hit a control.
bool clockHandleTouch(int x, int y);
