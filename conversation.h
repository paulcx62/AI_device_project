#pragma once
// ============================================================
//  conversation.h - microphone capture and turn taking
// ============================================================
//  Owns the question "whose turn is it?" and everything that
//  follows from it: when the mic is open, when audio is streamed
//  upstream, when a turn ends, and whether the device hands back
//  to the user afterwards.
//
//  Board-independent. Capture happens through board.h, which also
//  says whether the hardware can listen and speak at the same time.
// ============================================================

#include <Arduino.h>

enum ConvState : uint8_t {
  CONV_IDLE = 0,     // nothing happening
  CONV_LISTENING,    // mic open, streaming to the relay
  CONV_THINKING,     // turn sent, waiting for the reply to start
  CONV_SPEAKING,     // reply playing
};

// ------------------------------------------------------------
//  WHO OWNS THE END OF A TURN
// ------------------------------------------------------------
//  true  = the RELAY's session uses server_vad / semantic_vad, so
//          OpenAI decides when the user has finished and commits
//          the buffer itself. The device must NOT send its own
//          commit or response.create, and must stop capturing when
//          told. Otherwise both ends manage the turn: the device
//          keeps streaming mic audio into a reply that is already
//          playing, and the display sits in "listening" throughout.
//  false = the device owns turn boundaries, ending them by tap,
//          wake word, or silence detection.
//
//  THIS MUST MATCH THE RELAY. Both mismatches fail: with the relay
//  detecting turns and this false you get the double-ownership
//  mess above; with the relay passive and this true, nothing is
//  ever sent.
// ------------------------------------------------------------
extern const bool SERVER_VAD_MODE;

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
bool conversationBegin(uint32_t sampleRate);
void conversationLoop();

// Notified whenever the state changes, so the UI can follow along
// without polling.
void conversationOnStateChange(void (*cb)(ConvState));
ConvState conversationState();

// ------------------------------------------------------------
//  Input events
// ------------------------------------------------------------
//  Both the wake word and a touch land here. Behaviour depends on
//  what is currently happening: open the mic, end the turn, or
//  interrupt a reply.
// ------------------------------------------------------------
void conversationTrigger();     // wake word, or a tap on the orb
void conversationStop();        // "Max Stop" / end phrase / exit gesture

// ------------------------------------------------------------
//  Continuous conversation
// ------------------------------------------------------------
//  Once entered, the mic reopens by itself after each reply, so
//  follow-up questions need no wake word. Ends on a stop gesture,
//  or by itself if nothing is said for a while.
// ------------------------------------------------------------
bool conversationModeActive();

// ------------------------------------------------------------
//  Relay event hooks - wire these to the RelayHandlers
// ------------------------------------------------------------
void conversationOnSpeechStopped();          // server VAD closed the turn
void conversationOnResponseCreated();
void conversationOnResponseDone(bool hadToolCall);
void conversationOnPlaybackFinished();       // audio layer drained
void conversationOnDisconnected();

// Smoothed 0..1 envelope of what the microphone is hearing, so the
// orb can react to the user's voice while listening.
float conversationMicLevel();
