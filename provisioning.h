#pragma once
// ============================================================
//  provisioning.h - credentials at runtime, not compile time
// ============================================================
//  Replaces the hardcoded WiFi details and shared DEVICE_TOKEN
//  with per-unit values held in NVS.
//
//  Two stages, because the two credentials have different needs:
//
//   1. WIFI - must come from a SoftAP portal. There is no network
//      yet, so there is no other way in. The device raises an
//      access point, you join it from a phone and fill in a form.
//
//   2. TOKEN - does NOT need typing. Once online the device shows
//      a short claim code and asks the relay for a token; you
//      enter that code in the relay's web UI while logged in.
//      The relay mints a token tied to your account and hands it
//      back. You never see or handle the secret, and the relay
//      knows whose device it is because YOU were authenticated,
//      rather than inferring it from a token someone pasted.
//
//  Result: one firmware image per board type, identity assigned
//  at provisioning, and no credentials in the repo at all.
// ============================================================

#include <Arduino.h>

enum ProvisionState : uint8_t {
  PROV_READY = 0,      // WiFi and token both present - nothing to do
  PROV_PORTAL,         // SoftAP up, waiting for someone to fill the form
  PROV_CONNECTING,     // trying the credentials just given
  PROV_CLAIMING,       // online, showing a code, waiting to be claimed
  PROV_FAILED,
};

// Called whenever the device should show the user something. Two
// short lines: what is happening, and what to do about it.
typedef void (*ProvisionStatusCb)(const char* line1, const char* line2);

// ------------------------------------------------------------
//  Lifecycle
// ------------------------------------------------------------
void provisionBegin(ProvisionStatusCb statusCb);

// Drives the portal, the connection attempt and the claim poll.
// Call every loop while state is not PROV_READY.
void provisionLoop();

ProvisionState provisionStatus();

// ------------------------------------------------------------
//  Stored values
// ------------------------------------------------------------
bool provisionHasWiFi();
bool provisionHasToken();
const char* provisionSsid();
const char* provisionPassword();
const char* provisionToken();
const char* provisionDeviceName();   // assigned by the relay at claim time

// Six characters, unambiguous alphabet, shown on screen while
// waiting to be claimed.
const char* provisionClaimCode();

// ------------------------------------------------------------
//  Reset
// ------------------------------------------------------------
//  wifiToo = false clears only the token, so a device can be moved
//  to a different account without retyping the network.
//
//  Worth exposing BOTH in Settings and as a hardware escape (hold
//  the power button at boot): a device that cannot reach a network
//  cannot be told anything through software.
// ------------------------------------------------------------
void provisionForget(bool wifiToo);

// ------------------------------------------------------------
//  Change network only
// ------------------------------------------------------------
//  Clears the WiFi credentials but KEEPS the token, so the device
//  reopens the setup portal and rejoins a different network while
//  staying the same device to the relay - no new claim code, no
//  re-pairing, and any per-device settings survive.
//
//  This is the common case: a device moves house or joins a phone
//  hotspot far more often than it changes owner.
// ------------------------------------------------------------
void provisionForgetWiFi();
