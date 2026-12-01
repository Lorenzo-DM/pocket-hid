#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// PocketHID configuration
// Never commit real credentials: put them in config_local.h (gitignored)
// or pass them via -D in build_flags.
#if __has_include("config_local.h")
#include "config_local.h"
#endif

#ifndef MK_FW_VERSION
#define MK_FW_VERSION "0.3.1"
#endif
#define MK_HOSTNAME   "pockethid"
#define MK_MDNS_NAME  "pockethid"
#define MK_WS_PORT    80

// BLE
#define MK_BLE_NAME "PocketHID"

// Captive portal hotspot (AP): WPA2, min 8 characters.
// Actual SSID: <MK_AP_BASE_SSID>-XXXX (last 2 MAC bytes)
#define MK_AP_BASE_SSID "PocketHID"
#define MK_AP_PASS      "pockethid1"

// Default WiFi credentials (repo placeholders):
// create firmware/src/config_local.h with real values, see config_local.h.example
#ifndef WIFI_SSID
#define WIFI_SSID "YOUR_WIFI_SSID"
#endif
#ifndef WIFI_PASS
#define WIFI_PASS "YOUR_WIFI_PASSWORD"
#endif

// Optional auth token for WebSocket, OTA (/update), and WiFi setup (/save).
// Empty = no auth (trusted local network / initial testing only).
// Can also be set or cleared at runtime via /portal (stored in NVS).
#ifndef MK_TOKEN
#define MK_TOKEN ""
#endif

// Physical BOOT button on ESP32-S3 (GPIO 0, active LOW):
// hold for 5 seconds to clear the stored auth token.
#ifndef MK_BOOT_BTN_PIN
#define MK_BOOT_BTN_PIN 0
#endif

static constexpr size_t MK_TOKEN_MAX_LEN = 64;

#ifdef ARDUINO
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
inline portMUX_TYPE& mk_token_mux() {
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  return mux;
}
#endif

inline char* mk_token_buf_unlocked() {
  static char buf[MK_TOKEN_MAX_LEN + 1] = {0};
  static bool initialized = false;
  if (!initialized) {
    initialized = true;
    const char* def = MK_TOKEN;
    size_t n = strlen(def);
    if (n > MK_TOKEN_MAX_LEN) n = MK_TOKEN_MAX_LEN;
    memcpy(buf, def, n);
    buf[n] = '\0';
  }
  return buf;
}

inline bool mk_token_set(const char* token) {
  const char* src = token ? token : "";
  const size_t n = strlen(src);
  if (n > MK_TOKEN_MAX_LEN) return false;
#ifdef ARDUINO
  portENTER_CRITICAL(&mk_token_mux());
#endif
  char* buf = mk_token_buf_unlocked();
  memcpy(buf, src, n);
  buf[n] = '\0';
#ifdef ARDUINO
  portEXIT_CRITICAL(&mk_token_mux());
#endif
  return true;
}

inline bool mk_token_enabled() {
#ifdef ARDUINO
  portENTER_CRITICAL(&mk_token_mux());
#endif
  const bool enabled = mk_token_buf_unlocked()[0] != '\0';
#ifdef ARDUINO
  portEXIT_CRITICAL(&mk_token_mux());
#endif
  return enabled;
}

// Constant-time comparison to validate the configured token.
inline bool mk_token_valid(const char* candidate) {
  char expected[MK_TOKEN_MAX_LEN + 1];
#ifdef ARDUINO
  portENTER_CRITICAL(&mk_token_mux());
#endif
  const char* buf = mk_token_buf_unlocked();
  const size_t lenA = strlen(buf);
  memcpy(expected, buf, lenA + 1);
#ifdef ARDUINO
  portEXIT_CRITICAL(&mk_token_mux());
#endif

  if (lenA == 0) return true;
  if (!candidate) return false;
  const size_t lenB = strlen(candidate);
  uint8_t diff = (lenA != lenB) ? 1 : 0;
  const size_t n = (lenA < lenB) ? lenA : lenB;
  for (size_t i = 0; i < n; ++i) {
    diff |= static_cast<uint8_t>(expected[i] ^ candidate[i]);
  }
  return diff == 0;
}
