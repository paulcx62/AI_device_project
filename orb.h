#pragma once
// ============================================================
//  orb.h - the assistant's face
// ============================================================
//  A procedurally drawn orb that reacts to real audio. Board
//  independent: it draws through boardDisplay(), so the same code
//  runs on the Core2's 320x240 and the handheld's 320x480.
//
//  Deliberately NOT an image or a GIF. Decoding frames from
//  storage would compete with TLS, base64 and I2S for a CPU that
//  is already busy, and audio glitches are far more noticeable
//  than dropped animation frames. Drawing it ourselves also lets
//  it follow the actual amplitude rather than looping obliviously.
// ============================================================

#include <Arduino.h>
#include "conversation.h"

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
//  size is the sprite's square edge in pixels. It lives in PSRAM
//  (16bpp), so 280px costs about 157KB - budget for it alongside
//  the 2.5MB audio ring.
// ------------------------------------------------------------
bool orbBegin(int size);
bool orbReady();

// ------------------------------------------------------------
//  Drive
// ------------------------------------------------------------
void orbSetState(ConvState state);

// 0..1 envelope. Fed from the mic while listening and from
// playback while speaking, so the orb tracks whoever is talking.
void orbSetLevel(float level);

// Where to draw, and how big relative to the sprite. Scale below
// 1.0 shrinks the orb within its sprite - used for the small
// header badge when the transcript takes over the screen.
void orbSetPosition(int centreX, int centreY);
void orbSetScale(float scale);

// ------------------------------------------------------------
//  Render
// ------------------------------------------------------------
//  Call every loop; internally throttled. Skips frames when the
//  audio buffer is running low - a dropped animation frame is
//  invisible, a dropped audio chunk is not.
// ------------------------------------------------------------
void orbRender();

// Force a full redraw on the next call, e.g. after waking the
// screen or switching views.
void orbInvalidate();
