#pragma once
// ============================================================
//  transcript.h - what the assistant said, on screen
// ============================================================
//  Accumulates the streamed transcript into wrapped lines and
//  draws the most recent ones into a given region.
//
//  Text arrives a few words at a time, so wrapping happens as it
//  comes in rather than being recomputed on every frame - the
//  screen is redrawn far more often than the text changes.
//
//  Board independent: draws through boardDisplay().
// ============================================================

#include <Arduino.h>

bool transcriptBegin();

// Append streamed text. Handles wrapping at word boundaries and
// scrolls older lines off the top once full.
void transcriptAppend(const char* text, size_t len);

// Start a new entry. Call when a fresh response begins so replies
// don't run together.
void transcriptNewEntry();

void transcriptClear();
bool transcriptHasContent();

// True when the text has changed since the last render - lets the
// caller skip redrawing a static panel.
bool transcriptDirty();

// Draw the most recent lines that fit. textSize 1 is ~6px per
// character, which is what makes 320px wide readable at all.
void transcriptRender(int x, int y, int w, int h);
