#pragma once
// Persistent NVS storage for iohc-matter bridge configuration:
//   - Wi-Fi STA credentials ("wifi", legacy "wssid"/"wpass")
//   - Somfy 2W AES system key & hub address ("radio", legacy "syskey"/"src")
//   - Dynamic list of 1..16 Somfy 2W devices ("devs")
//   - One-shot Setup Portal trigger ("fsetup")
// All stored in NVS namespace "iohc" — survives reflashing & Matter.decommission().

#include <stddef.h>
#include <stdint.h>
#include "iohc_codec.h"

namespace iohc_store {

inline constexpr uint8_t MAX_DEVICES = 16;

enum class CoverKind : uint8_t {
  VENETIAN_TILT   = 0,  // Exterior Venetian blind (Lift + Tilt)
  ROLLER_LIFT     = 1,  // Roller shutter / screen (Lift only)
  EXTERIOR_SHADE  = 2,  // Exterior shade / awning (Lift only, exterior type)
};

struct __attribute__((packed)) DeviceEntry {
  uint8_t dst[3];
  uint8_t kind;         // CoverKind
  char label[32];       // UTF-8 name exposed to Matter BridgedDeviceBasicInformation
  char shortName[14];   // ASCII short name for E-Ink UI
};

extern DeviceEntry devices[MAX_DEVICES];
extern uint8_t deviceCount;

extern uint8_t systemKey[16];
extern uint8_t srcAddr[3];
bool hasKey();
bool copyRadioProfile(uint8_t src[3], uint8_t *key = nullptr);

extern char wifiSsid[33];
extern char wifiPass[65];
extern char otaManifestUrl[160];
extern bool autoOtaEnabled;
extern uint32_t lastOtaCheckDay;  // YYYYMMDD persisted in NVS to prevent 01:00 reboot loops

void loadAll();
bool saveKeyAndSrc(const uint8_t key[16], const uint8_t src[3]);
bool saveWifi(const char *ssid, const char *pass);
bool clearWifi();
bool saveOtaUrl(const char *url);
bool saveAutoOta(bool enabled);
bool saveLastOtaCheckDay(uint32_t yyyymmdd);
int findDevice(const uint8_t dst[3]);
bool upsertDevice(const uint8_t dst[3], const char *label, CoverKind kind,
                  const char *customShort = nullptr);
bool removeDevice(const uint8_t dst[3]);
bool setForceSetup(bool enable);
bool consumeForceSetup();
bool setForceOta(bool enable, bool forceInstall = false);
bool consumeForceOta(bool &forceInstallOut);
bool generateRandomKeyAndSrc();

}  // namespace iohc_store
