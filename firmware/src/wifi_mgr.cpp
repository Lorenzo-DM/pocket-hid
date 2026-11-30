#include "wifi_mgr.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <DNSServer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <atomic>
#include "config.h"
#include "ws_server.h"

static const char* NS = "mkcfg";
static SemaphoreHandle_t s_nvsMux = nullptr;
static DNSServer s_dns;
static bool s_dnsOn = false;
static String s_staSsid;          // active SSID (NVS or compiled-in)
static bool s_hasStaCreds = false;
static bool s_apActive = false;
static bool s_staUp = false;      // STA connected (IP acquired)
static bool s_mdnsStarted = false;
static bool s_apResumePending = false;
static uint32_t s_apResumeAt = 0;
static uint32_t s_lastWifiAttempt = 0;

// BOOT button hold-to-clear auth token (5 seconds)
static constexpr uint32_t BOOT_RESET_HOLD_MS = 5000;
static bool s_bootWasLow = false;
static bool s_bootResetDone = false;
static uint32_t s_bootLowSince = 0;

// Atomic flags: written by WiFi event / async_tcp tasks, consumed by loopTask
static std::atomic<bool> s_evtGotIp{false};
static std::atomic<bool> s_evtDisconnected{false};
static std::atomic<bool> s_rebootPending{false};
static uint32_t s_rebootAt = 0;

// ---------------------------------------------------------------------------

static String ap_ssid() {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char buf[24];
  snprintf(buf, sizeof(buf), "%s-%02X%02X", MK_AP_BASE_SSID, mac[4], mac[5]);
  return String(buf);
}

static bool is_valid_configured_ssid(const String& ssid) {
  return ssid.length() > 0 && ssid != "YOUR_WIFI_SSID";
}

// All s_dns / softAP / mDNS operations run exclusively on loopTask.
static void ap_start() {
  if (s_apActive) return;
  String apName = ap_ssid();
  WiFi.softAP(apName.c_str(), MK_AP_PASS);
  if (!s_dnsOn) s_dnsOn = s_dns.start(53, "*", WiFi.softAPIP());
  s_apActive = true;
  Serial.printf("[wifi] AP \"%s\" active, IP %s\n", apName.c_str(),
                WiFi.softAPIP().toString().c_str());
}

static void ap_stop() {
  if (!s_apActive) return;
  if (s_dnsOn) {
    s_dns.stop();
    s_dnsOn = false;
  }
  WiFi.softAPdisconnect(true);
  s_apActive = false;
  Serial.println("[wifi] AP stopped (STA connected)");
}

// Callback from WiFi event task: sets atomic flags only (no direct I/O)
static void on_wifi_event(WiFiEvent_t ev, WiFiEventInfo_t) {
  switch (ev) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      s_evtGotIp.store(true, std::memory_order_release);
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      s_evtDisconnected.store(true, std::memory_order_release);
      break;
    default:
      break;
  }
}

void wifi_begin() {
  if (!s_nvsMux) {
    s_nvsMux = xSemaphoreCreateMutex();
  }
  pinMode(MK_BOOT_BTN_PIN, INPUT_PULLUP);

  Preferences prefs;
  prefs.begin(NS, true);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  const bool hasNvsToken = prefs.isKey("token");
  String nvsToken = hasNvsToken ? prefs.getString("token", "") : "";
  prefs.end();

  if (hasNvsToken) {
    mk_token_set(nvsToken.c_str());
    Serial.printf("[auth] token from NVS: %s\n", mk_token_enabled() ? "enabled" : "disabled");
  } else {
    Serial.printf("[auth] token from compiled config: %s\n", mk_token_enabled() ? "enabled" : "disabled");
  }

  WiFi.mode(WIFI_AP_STA); // stay in AP_STA to toggle AP at runtime
  WiFi.setHostname(MK_HOSTNAME);
  WiFi.onEvent(on_wifi_event);
  ap_start(); // active immediately if credentials are missing or fail

  if (ssid.length() > 0) {
    s_staSsid = ssid;
    s_hasStaCreds = true;
    WiFi.begin(ssid.c_str(), pass.c_str());
    s_lastWifiAttempt = millis();
    Serial.printf("[wifi] STA from NVS: \"%s\"\n", ssid.c_str());
  } else if (is_valid_configured_ssid(String(WIFI_SSID))) {
    s_staSsid = WIFI_SSID;
    s_hasStaCreds = true;
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    s_lastWifiAttempt = millis();
    Serial.printf("[wifi] STA from compiled config: \"%s\"\n", WIFI_SSID);
  } else {
    s_staSsid = "";
    s_hasStaCreds = false;
    Serial.println("[wifi] no STA credentials configured: AP portal only");
  }
}

// Forward declaration (used by BOOT reset in wifi_loop)
static bool wifi_save_token(const String& token);

void wifi_loop() {
  const uint32_t now = millis();

  if (s_dnsOn) s_dns.processNextRequest();

  // STA connected event (IP acquired)
  if (s_evtGotIp.exchange(false, std::memory_order_acq_rel)) {
    s_staUp = true;
    s_apResumePending = false;
    ap_stop();
    Serial.printf("[wifi] STA connected: %s\n", WiFi.localIP().toString().c_str());
    if (!s_mdnsStarted) {
      if (MDNS.begin(MK_MDNS_NAME)) {
        MDNS.addService("http", "tcp", MK_WS_PORT);
        s_mdnsStarted = true;
        Serial.printf("[wifi] mDNS active: http://%s.local\n", MK_MDNS_NAME);
      }
    }
  }

  // STA disconnected event
  if (s_evtDisconnected.exchange(false, std::memory_order_acq_rel)) {
    if (s_staUp) {
      s_staUp = false;
      if (s_mdnsStarted) {
        MDNS.end();
        s_mdnsStarted = false;
      }
      // Re-enable AP only if outage persists (avoids router blips)
      s_apResumeAt = now + 15000;
      s_apResumePending = true;
    }
  }

  // Periodic STA reconnect only when valid credentials exist
  if (s_hasStaCreds && WiFi.status() != WL_CONNECTED) {
    if (static_cast<int32_t>(now - s_lastWifiAttempt) >= 10000) {
      s_lastWifiAttempt = now;
      Serial.println("[wifi] STA disconnected, retrying...");
      WiFi.disconnect();
      WiFi.begin();
    }
  }

  // STA stayed down past grace period: re-enable fallback AP
  if (!s_staUp && s_apResumePending &&
      static_cast<int32_t>(now - s_apResumeAt) >= 0) {
    s_apResumePending = false;
    ap_start();
  }

  // Scheduled reboot after saving credentials
  if (s_rebootPending.load(std::memory_order_acquire) &&
      static_cast<int32_t>(now - s_rebootAt) >= 0) {
    Serial.println("[wifi] rebooting to apply new credentials");
    delay(100);
    ESP.restart();
  }

  // Physical BOOT button (GPIO 0): hold 5s to clear stored auth token
  if (digitalRead(MK_BOOT_BTN_PIN) == LOW) {
    if (!s_bootWasLow) {
      s_bootWasLow = true;
      s_bootResetDone = false;
      s_bootLowSince = now;
    } else if (!s_bootResetDone &&
               static_cast<uint32_t>(now - s_bootLowSince) >= BOOT_RESET_HOLD_MS) {
      s_bootResetDone = true;
      if (mk_token_enabled()) {
        if (wifi_save_token("")) {
          Serial.println("[auth] BOOT button held 5s: auth token cleared");
        } else {
          Serial.println("[auth] BOOT button held 5s: failed to clear token in NVS");
        }
      }
    }
  } else {
    s_bootWasLow = false;
    s_bootResetDone = false;
  }
}

static bool wifi_save_credentials(const String& ssid, const String& pass) {
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 63) return false;
  if (!s_nvsMux || xSemaphoreTake(s_nvsMux, portMAX_DELAY) != pdTRUE) return false;
  Preferences prefs;
  bool ok = prefs.begin(NS, false);
  if (ok) {
    ok = (prefs.putString("ssid", ssid) == ssid.length()) &&
         (prefs.putString("pass", pass) == pass.length());
    prefs.end();
  }
  xSemaphoreGive(s_nvsMux);
  return ok;
}

static bool wifi_save_token(const String& token) {
  if (token.length() > MK_TOKEN_MAX_LEN) return false;
  if (!s_nvsMux || xSemaphoreTake(s_nvsMux, portMAX_DELAY) != pdTRUE) return false;
  Preferences prefs;
  bool ok = prefs.begin(NS, false);
  if (ok) {
    ok = (prefs.putString("token", token) == token.length());
    prefs.end();
  }
  if (ok) {
    ok = mk_token_set(token.c_str());
  }
  xSemaphoreGive(s_nvsMux);
  return ok;
}

static String extract_portal_token(AsyncWebServerRequest* req) {
  if (req->hasHeader("X-MK-Token")) return req->header("X-MK-Token");
  if (req->hasParam("token", true)) return req->getParam("token", true)->value();
  if (req->hasParam("token")) return req->getParam("token")->value();
  return "";
}

// ---------------------------------------------------------------------------
// Portal: config page + captive portal probes + diagnostics
// ---------------------------------------------------------------------------

static String build_portal_html(bool hasPwa) {
  String html =
    "<!doctype html><html lang='en'><head>"
    "<meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>PocketHID — WiFi Setup</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:system-ui,-apple-system,sans-serif;background:#0b0d11;color:#eef1f7;"
    "max-width:440px;margin:0 auto;padding:20px 16px 32px;line-height:1.4}"
    "h1{margin:0 0 6px;font-size:1.35rem}"
    ".nav{display:flex;gap:6px;margin-bottom:18px;padding:4px;border-radius:12px;"
    "background:#141821;border:1px solid #232a39}"
    ".nav a{flex:1;text-align:center;padding:9px 8px;border-radius:9px;"
    "text-decoration:none;color:#8b95a8;font-size:.86rem;font-weight:600}"
    ".nav a.cur{background:#1c2230;color:#eef1f7}"
    ".card{background:#141821;border:1px solid #232a39;border-radius:16px;padding:18px;margin-bottom:14px}"
    ".card h2{margin:0 0 6px;font-size:1.05rem}"
    ".m{color:#8b95a8;font-size:.86rem;margin:0 0 12px}"
    "label{display:block;font-size:.86rem;color:#8b95a8;margin:10px 0 6px}"
    "input{width:100%;padding:12px;border-radius:10px;"
    "border:1px solid #2e374a;background:#0b0d11;color:#eef1f7;font-size:1rem}"
    "button,.btn{display:block;width:100%;padding:13px 16px;margin-top:14px;border:none;"
    "border-radius:10px;background:#3b82f6;color:#fff;font-size:.95rem;font-weight:600;"
    "text-align:center;text-decoration:none;cursor:pointer}"
    "</style></head><body>"
    "<nav class='nav'>";
  if (hasPwa) {
    html += "<a href='/'>Web Remote</a>";
    html += "<a class='cur' href='/portal'>WiFi Setup</a>";
  } else {
    html += "<a class='cur' href='/'>WiFi Setup</a>";
  }
  html +=
    "<a href='/update'>OTA Update</a>"
    "</nav>";
  if (hasPwa) {
    html +=
      "<div class='card'>"
      "<h2>Control via Access Point</h2>"
      "<p class='m'>Use trackpad, keyboard, remote, and macros directly over this hotspot without configuring home WiFi.</p>"
      "<a class='btn' href='/'>Open Web Remote</a>"
      "</div>";
  }
  html +=
    "<div class='card'>"
    "<h1>WiFi Setup</h1>"
    "<p class='m'>Connect PocketHID to your home WiFi. Credentials are stored on the device (NVS).</p>"
    "<form method='POST' action='/save'>"
    "<label>SSID</label><input name='ssid' maxlength='32' autocomplete='off' required>"
    "<label>Password</label><input name='pass' type='password' maxlength='63'>";
  if (mk_token_enabled()) {
    html += "<label>Token</label><input name='token' type='password' required>";
  }
  html +=
    "<button type='submit'>Save and reboot</button>"
    "</form></div>"
    "<div class='card'>"
    "<h2>Security (Auth Token)</h2>";
  if (mk_token_enabled()) {
    html +=
      "<p class='m'>Auth token is <strong>enabled</strong>. Enter the current token to change it, or leave New Token empty to disable.</p>"
      "<form method='POST' action='/save-token'>"
      "<label>Current token</label><input name='token' type='password' required>"
      "<label>New token</label><input name='new_token' type='password' maxlength='64' placeholder='leave empty to disable'>"
      "<button type='submit'>Update token</button>";
  } else {
    html +=
      "<p class='m'>Auth token is <strong>disabled</strong>. Set a secret key to protect WebSocket, WiFi Setup, and OTA Update on shared networks.</p>"
      "<form method='POST' action='/save-token'>"
      "<label>New token</label><input name='new_token' type='password' maxlength='64' placeholder='enter secret key' required>"
      "<button type='submit'>Enable token</button>";
  }
  html +=
    "</form>"
    "<p class='m' style='margin:12px 0 0;font-size:.8rem'>Forgot your token? Hold the ESP32 <strong>BOOT</strong> button for 5 seconds to clear it.</p>"
    "</div>"
    "</body></html>";
  return html;
}

static String build_token_saved_html(bool enabled, const char* portalBase) {
  String html =
    "<!doctype html><html lang='en'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>PocketHID — Token Updated</title>"
    "<style>"
    "body{font-family:system-ui,-apple-system,sans-serif;background:#0b0d11;color:#eef1f7;"
    "max-width:440px;margin:0 auto;padding:24px 16px;line-height:1.45}"
    ".card{background:#141821;border:1px solid #232a39;border-radius:16px;padding:18px}"
    ".m{color:#8b95a8;font-size:.9rem}"
    "a.btn{display:block;margin-top:14px;padding:13px 16px;border-radius:10px;"
    "background:#3b82f6;color:#fff;font-weight:600;text-align:center;text-decoration:none}"
    "</style></head><body><div class='card'>";
  if (enabled) {
    html +=
      "<h1 style='margin:0 0 8px;font-size:1.25rem'>Auth token enabled</h1>"
      "<p class='m'>Your secret key has been saved in NVS and is active immediately for WebSocket, WiFi Setup, and OTA Update.</p>";
  } else {
    html +=
      "<h1 style='margin:0 0 8px;font-size:1.25rem'>Auth token disabled</h1>"
      "<p class='m'>Authentication has been disabled and cleared from NVS.</p>";
  }
  html += "<a class='btn' href='";
  html += portalBase;
  html += "'>Back to WiFi Setup</a></div></body></html>";
  return html;
}

static const char SAVED_HTML[] =
  "<!doctype html><html lang='en'><head><meta charset='utf-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>PocketHID — Saved</title>"
  "<style>"
  "body{font-family:system-ui,-apple-system,sans-serif;background:#0b0d11;color:#eef1f7;"
  "max-width:440px;margin:0 auto;padding:24px 16px;line-height:1.45}"
  ".card{background:#141821;border:1px solid #232a39;border-radius:16px;padding:18px}"
  ".m{color:#8b95a8;font-size:.9rem}"
  "a.btn{display:block;margin-top:14px;padding:13px 16px;border-radius:10px;"
  "background:#3b82f6;color:#fff;font-weight:600;text-align:center;text-decoration:none}"
  "</style></head><body>"
  "<div class='card'>"
  "<h1 style='margin:0 0 8px;font-size:1.25rem'>Credentials saved</h1>"
  "<p class='m'>The device is rebooting and connecting to your WiFi network. "
  "Once connected, open the Web Remote at <strong>http://pockethid.local/</strong>.</p>"
  "<a class='btn' href='http://pockethid.local/'>Open http://pockethid.local/</a>"
  "</div></body></html>";

void wifi_portal_routes(AsyncWebServer& server, const char* portalBase) {
  const bool hasPwa = strcmp(portalBase, "/") != 0;

  // Configuration page ("/" without PWA, "/portal" when PWA is mounted)
  server.on(portalBase, HTTP_GET, [hasPwa](AsyncWebServerRequest* req) {
    req->send(200, "text/html", build_portal_html(hasPwa));
  });

  server.on("/save", HTTP_POST, [](AsyncWebServerRequest* req) {
    const String token = extract_portal_token(req);
    if (!mk_token_valid(token.c_str())) {
      req->send(401, "text/plain", "invalid token");
      return;
    }
    if (!req->hasParam("ssid", true)) {
      req->send(400, "text/plain", "missing ssid");
      return;
    }
    String ssid = req->getParam("ssid", true)->value();
    String pass = req->hasParam("pass", true) ? req->getParam("pass", true)->value() : "";
    if (!wifi_save_credentials(ssid, pass)) {
      req->send(400, "text/plain", "invalid parameters");
      return;
    }
    s_rebootAt = millis() + 1500;
    s_rebootPending.store(true, std::memory_order_release);
    req->send(200, "text/html", SAVED_HTML);
  });

  const String portalPath(portalBase);
  server.on("/save-token", HTTP_POST, [portalPath](AsyncWebServerRequest* req) {
    const String currentToken = extract_portal_token(req);
    if (!mk_token_valid(currentToken.c_str())) {
      req->send(401, "text/plain", "invalid token");
      return;
    }
    if (!req->hasParam("new_token", true)) {
      req->send(400, "text/plain", "missing new_token");
      return;
    }
    String newToken = req->getParam("new_token", true)->value();
    if (newToken.length() > MK_TOKEN_MAX_LEN) {
      req->send(400, "text/plain", "token too long (max 64 chars)");
      return;
    }
    if (!wifi_save_token(newToken)) {
      req->send(500, "text/plain", "failed to save token");
      return;
    }
    const bool enabled = newToken.length() > 0;
    if (enabled) {
      ws_server_disconnect_all();
    }
    Serial.printf("[auth] token updated via portal: %s\n", enabled ? "enabled" : "disabled");
    req->send(200, "text/html", build_token_saved_html(enabled, portalPath.c_str()));
  });

  // Quick diagnostics (serialized via ArduinoJson: safe with special SSIDs)
  server.on("/wifi-info", HTTP_GET, [](AsyncWebServerRequest* req) {
    const bool connected = (WiFi.status() == WL_CONNECTED);
    JsonDocument d;
    d["sta_ssid"] = s_staSsid;
    d["sta_connected"] = connected;
    d["ip"] = connected ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
    d["ap_ssid"] = ap_ssid();
    String out;
    serializeJson(d, out);
    req->send(200, "application/json", out);
  });

  // Captive portal probes (Android, iOS, Windows) -> redirect to portal
  String probeTarget = String("http://") + WiFi.softAPIP().toString() + portalBase;
  server.on("/generate_204", HTTP_GET, [probeTarget](AsyncWebServerRequest* req) {
    req->redirect(probeTarget);
  });
  server.on("/hotspot-detect.html", HTTP_GET, [probeTarget](AsyncWebServerRequest* req) {
    req->redirect(probeTarget);
  });
  server.on("/connecttest.txt", HTTP_GET, [probeTarget](AsyncWebServerRequest* req) {
    req->redirect(probeTarget);
  });
  server.on("/ncsi.txt", HTTP_GET, [probeTarget](AsyncWebServerRequest* req) {
    req->redirect(probeTarget);
  });
  server.on("/fwlink", HTTP_GET, [probeTarget](AsyncWebServerRequest* req) {
    req->redirect(probeTarget);
  });
}
