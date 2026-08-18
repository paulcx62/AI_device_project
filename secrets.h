#pragma once
// ============================================================
//  secrets.h - COPY THIS TO secrets.h AND FILL IT IN
// ============================================================
//  secrets.h is gitignored. This .example file is the one that
//  gets committed, so the required names are documented without
//  the values ever being in the repo.
//
//  Note there is no OpenAI key here, and there never will be:
//  the relay holds it server-side. The device only needs to prove
//  it is allowed to talk to the relay.
// ============================================================

#define WIFI_SSID       "TP-Link_DC6D"
#define WIFI_PASSWORD   "37909635"
//#define  WIFI_SSID     = "iPhone 16 Pro";
//#define  WIFI_PASSWORD = "12345678";
//#define  WIFI_SSID     = "TP-Link_DC6D";
//#define  WIFI_PASSWORD = "37909635";
//#define  WIFI_SSID     = "JasmineWifi";
//c#define  WIFI_PASSWORD = "countrylife";


// Relay hostname only - no https:// prefix, no trailing slash.
#define RELAY_HOST      "automated-build-plan.replit.app"
#define RELAY_PORT      443
#define RELAY_PATH      "/api/device"

// Must match one of the device tokens configured on the relay.
// Each device should have its own.
#define DEVICE_TOKEN    "0c4bcfe08584dca8b041c28b9efa2714"

#define WIFI_TIMEOUT_MS 20000
