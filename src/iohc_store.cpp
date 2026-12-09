#include "iohc_store.h"
#include <Arduino.h>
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

DeviceEntry devices[MAX_DEVICES];
uint8_t deviceCount = 0;

uint8_t systemKey[16] = {0};
bool hasSystemKey = false;
uint8_t srcAddr[3] = {0xEE, 0x94, 0x0B};
bool hasSrcAddr = false;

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

  if (prefs.isKey("syskey") && prefs.getBytesLength("syskey") == 16) {
    prefs.getBytes("syskey", systemKey, 16);
    hasSystemKey = true;
  }
  if (prefs.isKey("src") && prefs.getBytesLength("src") == 3) {
    prefs.getBytes("src", srcAddr, 3);
    hasSrcAddr = true;
  } else {
    esp_fill_random(srcAddr, 3);
    srcAddr[0] |= 0x40;
  }

  if (prefs.isKey("wssid")) {
    prefs.getString("wssid", wifiSsid, sizeof(wifiSsid));
    wifiSsid[sizeof(wifiSsid) - 1] = '\0';
  }
  if (prefs.isKey("wpass")) {
    prefs.getString("wpass", wifiPass, sizeof(wifiPass));
    wifiPass[sizeof(wifiPass) - 1] = '\0';
  }
  if (prefs.isKey("otaurl")) {
    prefs.getString("otaurl", otaManifestUrl, sizeof(otaManifestUrl));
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
    if (blobLen <= sizeof(buf)) {
      prefs.getBytes("devs", buf, blobLen);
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

bool saveKeyAndSrc() {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  if (hasSystemKey) prefs.putBytes("syskey", systemKey, 16);
  prefs.putBytes("src", srcAddr, 3);
  hasSrcAddr = true;
  prefs.end();
  return true;
}

bool saveWifi(const char *ssid, const char *pass) {
  if (!ssid) return false;
  size_t sLen = strlen(ssid);
  size_t pLen = pass ? strlen(pass) : 0;
  if (sLen == 0 || sLen > 32 || pLen > 64) return false;
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  prefs.putString("wssid", ssid);
  prefs.putString("wpass", pass ? pass : "");
  prefs.end();
  memcpy(wifiSsid, ssid, sLen + 1);
  if (pass) memcpy(wifiPass, pass, pLen + 1);
  else wifiPass[0] = '\0';
  return true;
}

void clearWifi() {
  Preferences prefs;
  if (prefs.begin("iohc", false)) {
    prefs.remove("wssid");
    prefs.remove("wpass");
    prefs.end();
  }
  wifiSsid[0] = '\0';
  wifiPass[0] = '\0';
}

bool saveOtaUrl(const char *url) {
  if (!url) url = "";
  size_t len = strlen(url);
  if (len >= sizeof(otaManifestUrl)) return false;
  if (len > 0 && strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return false;
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  if (len == 0) prefs.remove("otaurl");
  else prefs.putString("otaurl", url);
  prefs.end();
  memcpy(otaManifestUrl, url, len + 1);
  return true;
}

bool saveAutoOta(bool enabled) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  prefs.putBool("autoota", enabled);
  prefs.end();
  autoOtaEnabled = enabled;
  return true;
}

bool saveLastOtaCheckDay(uint32_t yyyymmdd) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  prefs.putULong("otaday", yyyymmdd);
  prefs.end();
  lastOtaCheckDay = yyyymmdd;
  return true;
}

bool saveDevices() {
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

bool upsertDevice(const uint8_t dst[3], const char *label, CoverKind kind,
                  const char *customShort) {
  int idx = findDevice(dst);
  if (idx < 0) {
    if (deviceCount >= MAX_DEVICES) return false;
    idx = deviceCount++;
    memset(&devices[idx], 0, sizeof(DeviceEntry));
    memcpy(devices[idx].dst, dst, 3);
  }
  devices[idx].kind = (uint8_t)kind;
  if (label && label[0]) {
    iohc_codec::copyUtf8Safe(devices[idx].label, sizeof(devices[idx].label), label);
  } else if (devices[idx].label[0] == '\0') {
    char hex[8];
    iohc_codec::toHexBuf(dst, 3, hex, sizeof(hex));
    snprintf(devices[idx].label, sizeof(devices[idx].label), "Zaluzie %s", hex);
  }
  if (customShort && customShort[0]) {
    strncpy(devices[idx].shortName, customShort, sizeof(devices[idx].shortName) - 1);
    devices[idx].shortName[sizeof(devices[idx].shortName) - 1] = '\0';
  } else {
    iohc_codec::makeShortName(devices[idx].label, devices[idx].shortName, sizeof(devices[idx].shortName));
  }
  return saveDevices();
}

bool removeDevice(const uint8_t dst[3]) {
  int idx = findDevice(dst);
  if (idx < 0) return false;
  for (uint8_t i = (uint8_t)idx; i + 1 < deviceCount; i++) {
    devices[i] = devices[i + 1];
  }
  deviceCount--;
  return saveDevices();
}

bool setForceSetup(bool enable) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  prefs.putBool("fsetup", enable);
  prefs.end();
  return true;
}

bool consumeForceSetup() {
  Preferences prefs;
  bool val = false;
  if (prefs.begin("iohc", false)) {
    if (prefs.isKey("fsetup")) {
      val = prefs.getBool("fsetup", false);
      if (val) prefs.putBool("fsetup", false);
    }
    prefs.end();
  }
  return val;
}

bool setForceOta(bool enable, bool forceInstall) {
  Preferences prefs;
  if (!prefs.begin("iohc", false)) return false;
  uint8_t mode = enable ? (forceInstall ? 2 : 1) : 0;
  prefs.putUChar("fota", mode);
  prefs.end();
  return true;
}

bool consumeForceOta(bool &forceInstallOut) {
  forceInstallOut = false;
  Preferences prefs;
  uint8_t mode = 0;
  if (prefs.begin("iohc", false)) {
    if (prefs.isKey("fota")) {
      mode = prefs.getUChar("fota", 0);
      if (mode != 0) prefs.putUChar("fota", 0);
    }
    prefs.end();
  }
  forceInstallOut = (mode == 2);
  return mode != 0;
}

void generateRandomKeyAndSrc() {
  esp_fill_random(systemKey, 16);
  esp_fill_random(srcAddr, 3);
  srcAddr[0] |= 0x40;
  hasSystemKey = true;
  saveKeyAndSrc();
}

}  // namespace iohc_store
