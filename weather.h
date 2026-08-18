#pragma once
// ============================================================
//  weather.h - the obligatory widget
// ============================================================
//  Holds no API key, knows no provider, does no HTTP. It asks the
//  relay for "weather" and draws whatever comes back.
//
//  That means the service can be swapped, the location changed, or
//  the units altered entirely server-side - none of it reaching
//  the firmware. The device just renders.
// ============================================================

#include <Arduino.h>

void weatherBegin();

// Ask the relay. Cheap to call - it won't re-request if the data
// is still fresh.
void weatherRequest(bool force);

// Fed from the relay's device.data callback when what == "weather".
void weatherOnData(const char* payload, size_t len);

// Draw into the region below the title bar.
void weatherDraw(int x, int y, int w, int h);

// True when new data has arrived and the view wants repainting.
bool weatherDirty();
