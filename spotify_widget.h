// spotify_widget.h — now-playing widget for the Waveshare ESP32-S3 handheld
//
// Fetches now-playing metadata and 320x320 RGB565 album art from the relay,
// off the main loop, and renders a full-width art view with overlaid text.
//
// Integration points are marked INTEGRATE: in the .cpp.

#pragma once

#include <stdint.h>

// Call once from setup(), after WiFi and Preferences are up.
void spotifyBegin();

// Call when VIEW_SPOTIFY is entered / left. Enter triggers an immediate
// fetch; exit stops all polling so the relay can go dormant.
void spotifyEnterView();
void spotifyExitView();

// Call every loop() iteration while view == VIEW_SPOTIFY.
// Non-blocking: schedules fetches and repaints when new data has landed.
void spotifyTick();

// Force a full repaint (e.g. after returning from another view).
void spotifyInvalidate();

// Poll interval, persisted to NVS. Exposed for the Settings view.
uint32_t spotifyGetPollIntervalMs();
void     spotifySetPollIntervalMs(uint32_t ms);

// Allowed interval steps for a Settings cycle control.
extern const uint32_t SPOTIFY_POLL_STEPS[];
extern const uint8_t  SPOTIFY_POLL_STEP_COUNT;
