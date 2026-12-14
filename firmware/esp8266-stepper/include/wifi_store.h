// Persistent WiFi & optional cloud credential storage in ESP8266 EEPROM.
//
// Lets an operator change the rail's 2.4 GHz WiFi (or Rail ID/Secret) from the
// onboard setup portal at 192.168.4.1 without re-flashing via PlatformIO.
// Any empty field falls back to compile-time defaults in include/secrets.h.
#pragma once

#include <Arduino.h>
#include <EEPROM.h>
#include <string.h>

static const uint32_t WIFI_STORE_MAGIC   = 0xAC564953UL;  // "ACVIS"
static const uint16_t WIFI_STORE_VERSION = 1;
static const size_t   WIFI_STORE_SIZE    = 512;

struct StoredWifiConfig {
  uint32_t magic;
  uint16_t version;
  uint8_t  forceApOnce;
  uint8_t  reserved;
  char     ssid[33];
  char     password[65];
  char     railId[65];
  char     railSecret[65];
  uint32_t crc32;
};

static_assert(sizeof(StoredWifiConfig) <= WIFI_STORE_SIZE, "StoredWifiConfig exceeds EEPROM size");

struct ActiveNetConfig {
  char ssid[33];
  char password[65];
  char railId[65];
  char railSecret[65];
  bool ssidFromStore;
  bool railFromStore;
  bool forceApOnce;
};

inline uint32_t wifiStoreCrc32(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 1) ? ((crc >> 1) ^ 0xEDB88320UL) : (crc >> 1);
    }
  }
  return ~crc;
}

inline void wifiStoreCopyStr(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  strncpy(dst, src, cap - 1);
  dst[cap - 1] = '\0';
}

inline void wifiStoreBegin() {
  static bool started = false;
  if (!started) {
    EEPROM.begin(WIFI_STORE_SIZE);
    started = true;
  }
}

inline bool wifiStoreLoad(StoredWifiConfig &out) {
  wifiStoreBegin();
  EEPROM.get(0, out);
  if (out.magic != WIFI_STORE_MAGIC || out.version != WIFI_STORE_VERSION) {
    memset(&out, 0, sizeof(out));
    return false;
  }
  uint32_t expected = wifiStoreCrc32(reinterpret_cast<const uint8_t *>(&out), offsetof(StoredWifiConfig, crc32));
  if (out.crc32 != expected) {
    memset(&out, 0, sizeof(out));
    return false;
  }
  out.ssid[sizeof(out.ssid) - 1] = '\0';
  out.password[sizeof(out.password) - 1] = '\0';
  out.railId[sizeof(out.railId) - 1] = '\0';
  out.railSecret[sizeof(out.railSecret) - 1] = '\0';
  return true;
}

inline bool wifiStoreSave(StoredWifiConfig &cfg) {
  wifiStoreBegin();
  cfg.magic = WIFI_STORE_MAGIC;
  cfg.version = WIFI_STORE_VERSION;
  cfg.reserved = 0;
  cfg.ssid[sizeof(cfg.ssid) - 1] = '\0';
  cfg.password[sizeof(cfg.password) - 1] = '\0';
  cfg.railId[sizeof(cfg.railId) - 1] = '\0';
  cfg.railSecret[sizeof(cfg.railSecret) - 1] = '\0';
  cfg.crc32 = wifiStoreCrc32(reinterpret_cast<const uint8_t *>(&cfg), offsetof(StoredWifiConfig, crc32));
  EEPROM.put(0, cfg);
  return EEPROM.commit();
}

inline bool wifiStoreClear() {
  wifiStoreBegin();
  StoredWifiConfig empty;
  memset(&empty, 0, sizeof(empty));
  EEPROM.put(0, empty);
  return EEPROM.commit();
}

inline bool wifiStoreSetForceApOnce(bool value) {
  StoredWifiConfig cfg;
  if (!wifiStoreLoad(cfg)) {
    memset(&cfg, 0, sizeof(cfg));
  }
  cfg.forceApOnce = value ? 1 : 0;
  return wifiStoreSave(cfg);
}

inline void wifiStoreResolve(ActiveNetConfig &out,
                             const char *defaultSsid,
                             const char *defaultPass,
                             const char *defaultRailId,
                             const char *defaultRailSecret) {
  memset(&out, 0, sizeof(out));
  StoredWifiConfig stored;
  bool valid = wifiStoreLoad(stored);

  if (valid && stored.ssid[0] != '\0') {
    wifiStoreCopyStr(out.ssid, sizeof(out.ssid), stored.ssid);
    wifiStoreCopyStr(out.password, sizeof(out.password), stored.password);
    out.ssidFromStore = true;
  } else {
    wifiStoreCopyStr(out.ssid, sizeof(out.ssid), defaultSsid);
    wifiStoreCopyStr(out.password, sizeof(out.password), defaultPass);
    out.ssidFromStore = false;
  }

  if (valid && stored.railId[0] != '\0') {
    wifiStoreCopyStr(out.railId, sizeof(out.railId), stored.railId);
    out.railFromStore = true;
  } else {
    wifiStoreCopyStr(out.railId, sizeof(out.railId), defaultRailId);
  }

  if (valid && stored.railSecret[0] != '\0') {
    wifiStoreCopyStr(out.railSecret, sizeof(out.railSecret), stored.railSecret);
    out.railFromStore = true;
  } else {
    wifiStoreCopyStr(out.railSecret, sizeof(out.railSecret), defaultRailSecret);
  }

  out.forceApOnce = valid && (stored.forceApOnce != 0);
}
