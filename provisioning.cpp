// ============================================================
//  provisioning.cpp
// ============================================================

#include "provisioning.h"
#include "board.h"
#include "json_scan.h"
#include "secrets.h"          // relay host/port/path only - no credentials

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>

static Preferences nvs;
static ProvisionStatusCb status = nullptr;
static ProvisionState state = PROV_READY;

static String ssid, password, token, deviceName;
static char claimCode[8] = "";

static WebServer* server = nullptr;
static DNSServer* dns = nullptr;

static uint32_t stateSinceMs = 0;
static uint32_t lastPollMs = 0;

static const uint32_t CONNECT_TIMEOUT_MS = 20000;
static const uint32_t CLAIM_POLL_MS      = 3000;
static const uint32_t CLAIM_TIMEOUT_MS   = 300000;   // 5 minutes

static void say(const char* a, const char* b) {
  Serial.printf("[prov] %s | %s\n", a, b ? b : "");
  if (status) status(a, b);
}

static void setState(ProvisionState s) {
  state = s;
  stateSinceMs = millis();
}

// ============================================================
//  Storage
// ============================================================
static void load() {
  nvs.begin("prov", true);
  ssid       = nvs.getString("ssid", "");
  password   = nvs.getString("pass", "");
  token      = nvs.getString("token", "");
  deviceName = nvs.getString("name", "");
  nvs.end();
}

static void saveWiFi(const String& s, const String& p) {
  nvs.begin("prov", false);
  nvs.putString("ssid", s);
  nvs.putString("pass", p);
  nvs.end();
  ssid = s; password = p;
}

static void saveToken(const String& t, const String& n) {
  nvs.begin("prov", false);
  nvs.putString("token", t);
  nvs.putString("name", n);
  nvs.end();
  token = t; deviceName = n;
}

void provisionForgetWiFi() {
  nvs.begin("prov", false);
  nvs.remove("ssid");
  nvs.remove("pass");
  nvs.end();
  Serial.println("[prov] wifi forgotten - token kept, reopening portal");
  delay(200);
  ESP.restart();
}

void provisionForget(bool wifiToo) {
  nvs.begin("prov", false);
  nvs.remove("token");
  nvs.remove("name");
  if (wifiToo) { nvs.remove("ssid"); nvs.remove("pass"); }
  nvs.end();
  Serial.printf("[prov] forgotten (%s)\n", wifiToo ? "wifi + token" : "token");
  delay(200);
  ESP.restart();
}

bool provisionHasWiFi()  { return ssid.length() > 0; }
bool provisionHasToken() { return token.length() > 0; }
const char* provisionSsid()       { return ssid.c_str(); }
const char* provisionPassword()   { return password.c_str(); }
const char* provisionToken()      { return token.c_str(); }
const char* provisionDeviceName() { return deviceName.c_str(); }
const char* provisionClaimCode()  { return claimCode; }
ProvisionState provisionStatus()  { return state; }

// ============================================================
//  Claim code
// ============================================================
//  Alphabet excludes O/0 and I/1 - the code gets read off a small
//  screen and typed into a browser, and those are the pairs people
//  get wrong.
static void makeClaimCode() {
  static const char* ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  for (int i = 0; i < 6; i++) claimCode[i] = ALPHABET[esp_random() % 32];
  claimCode[6] = '\0';
}

// ============================================================
//  Captive portal
// ============================================================
static const char* PORTAL_HTML =
  "<!DOCTYPE html><html><head><meta name=viewport "
  "content='width=device-width,initial-scale=1'>"
  "<title>Assistant setup</title><style>"
  "body{font-family:system-ui;background:#111;color:#eee;margin:0;padding:24px}"
  "h1{font-size:20px;font-weight:500}label{display:block;margin:18px 0 6px;color:#9aa}"
  "input,select{width:100%;box-sizing:border-box;padding:12px;font-size:16px;"
  "border-radius:8px;border:1px solid #444;background:#1b1b1b;color:#eee}"
  "button{margin-top:24px;width:100%;padding:14px;font-size:16px;border:0;"
  "border-radius:8px;background:#2a7;color:#000}"
  "p{color:#889;font-size:14px;line-height:1.5}</style></head><body>"
  "<h1>Connect your assistant</h1>"
  "<p>Choose your network. The device will restart and show a short code "
  "to finish setup.</p>"
  "<form action='/save' method='POST'>"
  "<label>Network</label><select name='ssid' id='s'></select>"
  "<label>Password</label><input name='pass' type='password'>"
  "<button type='submit'>Save</button></form>"
  "<script>fetch('/scan').then(r=>r.json()).then(n=>{"
  "document.getElementById('s').innerHTML="
  "n.map(x=>`<option>${x}</option>`).join('')})</script>"
  "</body></html>";

static void handleRoot()  { server->send(200, "text/html", PORTAL_HTML); }

static void handleScan() {
  int n = WiFi.scanNetworks();
  String out = "[";
  for (int i = 0; i < n && i < 20; i++) {
    if (i) out += ",";
    out += "\"" + WiFi.SSID(i) + "\"";
  }
  out += "]";
  server->send(200, "application/json", out);
}

static void handleSave() {
  String s = server->arg("ssid");
  String p = server->arg("pass");
  if (s.length() == 0) {
    server->send(400, "text/html", "<p>Pick a network.</p>");
    return;
  }
  saveWiFi(s, p);
  server->send(200, "text/html",
               "<body style='font-family:system-ui;background:#111;color:#eee;"
               "padding:24px'><h1>Saved</h1><p>The device is restarting. "
               "Watch its screen for a setup code.</p></body>");
  delay(600);
  ESP.restart();
}

static void startPortal() {
  char ap[32];
  snprintf(ap, sizeof(ap), "%s-setup", BOARD_NAME);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(ap);

  dns = new DNSServer();
  dns->start(53, "*", WiFi.softAPIP());     // captive: any host resolves here

  server = new WebServer(80);
  server->on("/", handleRoot);
  server->on("/scan", handleScan);
  server->on("/save", HTTP_POST, handleSave);
  server->onNotFound(handleRoot);           // so the phone pops the portal
  server->begin();

  Serial.printf("[prov] portal up: SSID %s, http://%s\n",
                ap, WiFi.softAPIP().toString().c_str());
  say("Setup needed", ap);
  setState(PROV_PORTAL);
}

// ============================================================
//  Claim exchange
// ============================================================
//  POST {code, board, role} -> 202 while unclaimed, 200 with the
//  token once you have entered the code in the relay's UI.
static bool claimAttempt() {
  WiFiClientSecure client;
  client.setInsecure();          // no cert store on device; TLS still applies

  HTTPClient http;
  char url[160];
  snprintf(url, sizeof(url), "https://%s:%u/api/claim", RELAY_HOST, RELAY_PORT);
  if (!http.begin(client, url)) return false;

  http.addHeader("Content-Type", "application/json");
  char body[192];
  snprintf(body, sizeof(body),
           "{\"code\":\"%s\",\"board\":\"%s\",\"role\":\"%s\"}",
           claimCode, BOARD_NAME, BOARD_ROLE);

  int rc = http.POST((uint8_t*)body, strlen(body));
  String resp = http.getString();
  http.end();

  if (rc == 200) {
    const char* v = nullptr; size_t n = 0;
    if (jsonFindString(resp.c_str(), resp.length(), "token", &v, &n)) {
      String t(v, n), nm;
      const char* p = nullptr; size_t pn = 0;
      if (jsonFindString(resp.c_str(), resp.length(), "name", &p, &pn)) {
        nm = String(p, pn);
      }
      saveToken(t, nm);
      Serial.printf("[prov] claimed as \"%s\"\n", nm.c_str());
      return true;
    }
    Serial.println("[prov] 200 but no token in the response");
    return false;
  }

  if (rc != 202) Serial.printf("[prov] claim HTTP %d\n", rc);
  return false;    // 202 = not claimed yet, keep polling
}

// ============================================================
//  Lifecycle
// ============================================================
void provisionBegin(ProvisionStatusCb statusCb) {
  status = statusCb;
  load();

  if (!provisionHasWiFi()) { startPortal(); return; }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(ssid.c_str(), password.c_str());
  say("Connecting", ssid.c_str());
  setState(PROV_CONNECTING);
}

void provisionLoop() {
  switch (state) {

    case PROV_PORTAL:
      dns->processNextRequest();
      server->handleClient();
      break;

    case PROV_CONNECTING:
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[prov] wifi ok, IP %s\n",
                      WiFi.localIP().toString().c_str());
        if (provisionHasToken()) { setState(PROV_READY); break; }

        makeClaimCode();
        say("Enter this code", claimCode);
        lastPollMs = 0;
        setState(PROV_CLAIMING);

      } else if (millis() - stateSinceMs > CONNECT_TIMEOUT_MS) {
        // Credentials no longer work - raise the portal rather than
        // retrying forever. A pocket device moves networks.
        Serial.println("[prov] wifi failed - reopening portal");
        startPortal();
      }
      break;

    case PROV_CLAIMING:
      if (millis() - lastPollMs < CLAIM_POLL_MS) break;
      lastPollMs = millis();

      if (claimAttempt()) {
        say("Paired", provisionDeviceName());
        delay(900);
        ESP.restart();                 // come back up as a normal device
      } else if (millis() - stateSinceMs > CLAIM_TIMEOUT_MS) {
        // Codes are short-lived on purpose: an unclaimed one that
        // lingers is just a guessing target.
        makeClaimCode();
        say("Enter this code", claimCode);
        setState(PROV_CLAIMING);
      }
      break;

    default:
      break;
  }
}
