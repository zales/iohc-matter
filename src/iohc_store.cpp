#include "iohc_store.h"
#include <Arduino.h>
#include <atomic>
#include <Preferences.h>
#include <esp_random.h>
#include <string.h>

namespace iohc_store {

static constexpr uint16_t BLOB_MAGIC = 0x494F;  // "IO"
static constexpr uint8_t BLOB_VERSION = 1;

struct __attribute__((packed)) DeviceBlobHeader {
  uint16_t magic;
  uint8_t version;
  uint8_t count;
};

// Keep paired values in one NVS write so interrupted updates cannot mix profiles.
struct WifiProfile {
  char ssid[33];
  char pass[65];
};

struct RadioProfile {
  uint8_t key[16];
  uint8_t src[3];
};

DeviceEntry devices[MAX_DEVICES];
uint8_t deviceCount = 0;

uint8_t systemKey[16] = {0};
static std::atomic_bool hasSystemKey{false};
static portMUX_TYPE profileMux = portMUX_INITIALIZER_UNLOCKED;
uint8_t srcAddr[3] = {0x42, 0x00, 0x01};
static bool hasSrcAddr = false;

char wifiSsid[33] = "";
char wifiPass[65] = "";
char otaManifestUrl[160] = "";
bool autoOtaEnabled = true;
uint32_t lastOtaCheckDay = 0;

#ifndef DEFAULT_OTA_MANIFEST_URL
#define DEFAULT_OTA_MANIFEST_URL ""
#endif

void loadAll() {
  Preferences prefs;
  deviceCount = 0;
  hasSystemKey = false;
  hasSrcAddr = false;
  wifiSsid[0] = '\0';
  wifiPass[0] = '\0';
  snprintf(otaManifestUrl, sizeof(otaManifestUrl), "%s", DEFAULT_OTA_MANIFEST_URL);
  autoOtaEnabled = true;
  lastOtaCheckDay = 0;

  if (!prefs.begin("iohc", true)) return;

  if (prefs.isKey("radio")) {
    RadioProfile profile{};
    if (prefs.getBytes("radio", &profile, sizeof(profile)) == sizeof(profile)) {
      memcpy(systemKey, profile.key, sizeof(systemKey));
      memcpy(srcAddr, profile.src, sizeof(srcAddr));
      hasSystemKey = hasSrcAddr = true;
    } else {
      Serial.println("[NVS] Cannot load radio profile");
    }
  } else {
    hasSystemKey = prefs.isKey("syskey") && prefs.getBytes("syskey", systemKey, 16) == 16;
    hasSrcAddr = prefs.isKey("src") && prefs.getBytes("src", srcAddr, 3) == 3;
    if (!hasSrcAddr) {
      esp_fill_random(srcAddr, 3);
      srcAddr[0] |= 0x40;
    }
  }

  if (prefs.isKey("wifi")) {
    WifiProfile profile{};
    if (prefs.getBytes("wifi", &profile, sizeof(profile)) == sizeof(profile)) {
      memcpy(wifiSsid, profile.ssid, sizeof(wifiSsid));
      memcpy(wifiPass, profile.pass, sizeof(wifiPass));
    } else {
      Serial.println("[NVS] Cannot load Wi-Fi profile");
    }
  } else {
    if (prefs.isKey("wssid")) prefs.getString("wssid", wifiSsid, sizeof(wifiSsid));
    if (prefs.isKey("wpass")) prefs.getString("wpass", wifiPass, sizeof(wifiPass));
  }
  wifiSsid[sizeof(wifiSsid) - 1] = '\0';
  wifiPass[sizeof(wifiPass) - 1] = '\0';
  if (prefs.isKey("otaurl")) {
    if (!prefs.getString("otaurl", otaManifestUrl, sizeof(otaManifestUrl))) {
      otaManifestUrl[0] = '\0';
      Serial.println("[NVS] Cannot load OTA URL");
    }
    otaManifestUrl[sizeof(otaManifestUrl) - 1] = '\0';
  }
  if (prefs.isKey("autoota")) {
    autoOtaEnabled = prefs.getBool("autoota", true);
  }
  if (prefs.isKey("otaday")) {
    lastOtaCheckDay = prefs.getULong("otaday", 0);
  }

  size_t blobLen = prefs.isKey("devs") ? prefs.getBytesLength("devs") : 0;
  if (blobLen >= sizeof(DeviceBlobHeader)) {
    uint8_t buf[sizeof(DeviceBlobHeader) + MAX_DEVICES * sizeof(DeviceEntry)];
    if (blobLen <= sizeof(buf) && prefs.getBytes("devs", buf, blobLen) == blobLen) {
      DeviceBlobHeader hdr{};
      memcpy(&hdr, buf, sizeof(hdr));
      if (hdr.magic == BLOB_MAGIC && hdr.version == BLOB_VERSION &&
          hdr.count <= MAX_DEVICES &&
          blobLen == sizeof(DeviceBlobHeader) + hdr.count * sizeof(DeviceEntry)) {
        deviceCount = hdr.count;
        if (deviceCount > 0) {
          memcpy(devices, buf + sizeof(DeviceBlobHeader), deviceCount * sizeof(DeviceEntry));
        }
        for (uint8_t i = 0; i < deviceCount; i++) {
          devices[i].label[sizeof(devices[i].label) - 1] = '\0';
          devices[i].shortName[sizeof(devices[i].shortName) - 1] = '\0';
          if (devices[i].shortName[0] == '\0') {
            iohc_codec::makeShortName(devices[i].label, devices[i].shortName, sizeof(devices[i].shortName));
          }
        }
      }
    }
  }
  prefs.end();
}

bool hasKey() { return hasSystemKey.load(); }

bool copyRadioProfile(uint8_t src[3], uint8_t *key) {
  portENTER_CRITICAL(&profileMux);
  memcpy(src, srcAddr, sizeof(srcAddr));
  bool present = hasKey();
  if (key && present) memcpy(key, systemKey, sizeof(systemKey));
  portEXIT_CRITICAL(&profileMux);
  return present;
}

bool saveKeyAndSrc(const uint8_t key[16], const uint8_t src[3]) {
  RadioProfile profile{};
  memcpy(profile.key, key, sizeof(profile.key));
  memcpy(profile.src, src, sizeof(profile.src));
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putBytes("radio", &profile, sizeof(profile)) == sizeof(profile);
  prefs.end();
  if (!ok) return false;
  portENTER_CRITICAL(&profileMux);
  memcpy(systemKey, profile.key, sizeof(systemKey));
  memcpy(srcAddr, profile.src, sizeof(srcAddr));
  hasSystemKey = hasSrcAddr = true;
  portEXIT_CRITICAL(&profileMux);
  return true;
}

bool saveWifi(const char *ssid, const char *pass) {
  if (!ssid) return false;
  size_t sLen = strlen(ssid);
  size_t pLen = pass ? strlen(pass) : 0;
  if (sLen == 0 || sLen > 32 || pLen > 64) return false;
  WifiProfile profile{};
  memcpy(profile.ssid, ssid, sLen);
  if (pass) memcpy(profile.pass, pass, pLen);
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putBytes("wifi", &profile, sizeof(profile)) == sizeof(profile);
  prefs.end();
  if (!ok) return false;
  memcpy(wifiSsid, profile.ssid, sizeof(wifiSsid));
  memcpy(wifiPass, profile.pass, sizeof(wifiPass));
  return true;
}

bool clearWifi() {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = (!prefs.isKey("wssid") || prefs.remove("wssid")) &&
            (!prefs.isKey("wpass") || prefs.remove("wpass")) &&
            (!prefs.isKey("wifi") || prefs.remove("wifi"));
  prefs.end();
  if (!ok) return false;
  memset(wifiSsid, 0, sizeof(wifiSsid));
  memset(wifiPass, 0, sizeof(wifiPass));
  return true;
}

bool saveOtaUrl(const char *url) {
  if (!url) url = "";
  size_t len = strlen(url);
  if (len >= sizeof(otaManifestUrl)) return false;
  if (len > 0 && strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return false;
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putString("otaurl", url) == len;
  // putString returns zero for both an empty string and a failed write.
  if (!len) {
    char empty[1];
    ok = prefs.getString("otaurl", empty, sizeof(empty)) == 1 && empty[0] == '\0';
  }
  prefs.end();
  if (!ok) return false;
  memcpy(otaManifestUrl, url, len + 1);
  return true;
}

bool saveAutoOta(bool enabled) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putBool("autoota", enabled) == 1;
  prefs.end();
  if (!ok) return false;
  autoOtaEnabled = enabled;
  return true;
}

bool saveLastOtaCheckDay(uint32_t yyyymmdd) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putULong("otaday", yyyymmdd) == sizeof(yyyymmdd);
  prefs.end();
  if (!ok) return false;
  lastOtaCheckDay = yyyymmdd;
  return true;
}

static bool saveDevices() {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  uint8_t buf[sizeof(DeviceBlobHeader) + MAX_DEVICES * sizeof(DeviceEntry)];
  DeviceBlobHeader hdr{BLOB_MAGIC, BLOB_VERSION, deviceCount};
  memcpy(buf, &hdr, sizeof(hdr));
  if (deviceCount > 0) {
    memcpy(buf + sizeof(hdr), devices, deviceCount * sizeof(DeviceEntry));
  }
  size_t total = sizeof(hdr) + deviceCount * sizeof(DeviceEntry);
  bool ok = (prefs.putBytes("devs", buf, total) == total);
  prefs.end();
  return ok;
}

int findDevice(const uint8_t dst[3]) {
  for (uint8_t i = 0; i < deviceCount; i++) {
    if (memcmp(devices[i].dst, dst, 3) == 0) return i;
  }
  return -1;
}

bool upsertDevice(const uint8_t dst[3], const char *label, CoverKind kind, bool lowPower,
                  const char *customShort) {
  int idx = findDevice(dst);
  const uint8_t oldCount = deviceCount;
  DeviceEntry previous{};
  if (idx < 0) {
    if (deviceCount >= MAX_DEVICES) return false;
    idx = deviceCount++;
    memset(&devices[idx], 0, sizeof(DeviceEntry));
    memcpy(devices[idx].dst, dst, 3);
  } else {
    previous = devices[idx];
  }
  devices[idx].setProfile(kind, lowPower);
  if (label && label[0]) {
    iohc_codec::copyUtf8Safe(devices[idx].label, sizeof(devices[idx].label), label);
  } else if (devices[idx].label[0] == '\0') {
    char hex[8];
    iohc_codec::toHexBuf(dst, 3, hex, sizeof(hex));
    snprintf(devices[idx].label, sizeof(devices[idx].label), "Blind %s", hex);
  }
  if (customShort && customShort[0]) {
    strncpy(devices[idx].shortName, customShort, sizeof(devices[idx].shortName) - 1);
    devices[idx].shortName[sizeof(devices[idx].shortName) - 1] = '\0';
  } else if (!devices[idx].shortName[0] || strcmp(previous.label, devices[idx].label) != 0) {
    iohc_codec::makeShortName(devices[idx].label, devices[idx].shortName, sizeof(devices[idx].shortName));
  }
  if (saveDevices()) return true;
  devices[idx] = previous;
  deviceCount = oldCount;
  return false;
}

bool removeDevice(const uint8_t dst[3]) {
  int idx = findDevice(dst);
  if (idx < 0) return false;
  DeviceEntry removed = devices[idx];
  for (uint8_t i = (uint8_t)idx; i + 1 < deviceCount; i++) {
    devices[i] = devices[i + 1];
  }
  deviceCount--;
  if (saveDevices()) return true;
  for (int i = deviceCount; i > idx; --i) devices[i] = devices[i - 1];
  devices[idx] = removed;
  ++deviceCount;
  return false;
}

bool setForceSetup(bool enable) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  bool ok = prefs.putBool("fsetup", enable) == 1;
  prefs.end();
  return ok;
}

bool consumeForceSetup() {
  Preferences prefs;
  bool val = false;
  if (prefs.begin("iohc", false)) {
    if (prefs.isKey("fsetup")) {
      val = prefs.getBool("fsetup", false);
      if (val && prefs.putBool("fsetup", false) != 1)
        Serial.println("[NVS] Cannot clear setup request");
    }
    prefs.end();
  }
  return val;
}

bool setForceOta(bool enable, bool forceInstall) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  uint8_t mode = enable ? (forceInstall ? 2 : 1) : 0;
  bool ok = prefs.putUChar("fota", mode) == 1;
  prefs.end();
  return ok;
}

bool consumeForceOta(bool &forceInstallOut) {
  forceInstallOut = false;
  Preferences prefs;
  uint8_t mode = 0;
  if (prefs.begin("iohc", false)) {
    if (prefs.isKey("fota")) {
      mode = prefs.getUChar("fota", 0);
      if (mode != 0 && prefs.putUChar("fota", 0) != 1) {
        Serial.println("[NVS] Cannot clear OTA request; skipping update");
        mode = 0;
      }
    }
    prefs.end();
  }
  forceInstallOut = (mode == 2);
  return mode != 0;
}

bool generateRandomKeyAndSrc() {
  RadioProfile profile{};
  esp_fill_random(profile.key, sizeof(profile.key));
  esp_fill_random(profile.src, sizeof(profile.src));
  profile.src[0] |= 0x40;
  return saveKeyAndSrc(profile.key, profile.src);
}

}  // namespace iohc_store
