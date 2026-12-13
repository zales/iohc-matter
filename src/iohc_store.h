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
  VENETIAN_TILT   = 0,  // Venetian or louvre blind (Lift + Tilt)
  ROLLER_LIFT     = 1,  // Roller shutter / screen (Lift only)
  EXTERIOR_SHADE  = 2,  // Exterior shade / awning (Lift only, exterior type)
  HORIZONTAL_AWNING = 3,  // Extension increases the open percentage
  CURTAIN_TRACK = 4,
};

struct __attribute__((packed)) DeviceEntry {
  uint8_t dst[3];
  uint8_t profile;      // Version 1 stored only the kind; bit 7 was always zero.
  char label[32];       // UTF-8 name exposed to Matter BridgedDeviceBasicInformation
  char shortName[14];   // ASCII short name for E-Ink UI

  CoverKind kind() const { return static_cast<CoverKind>(profile & 0x7f); }
  bool lowPower() const { return (profile & 0x80) != 0; }
  void setProfile(CoverKind kind, bool battery) {
    profile = static_cast<uint8_t>(kind) | (battery ? 0x80 : 0);
  }
};
static_assert(sizeof(DeviceEntry) == 50, "Keep the v1 NVS device layout");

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
bool upsertDevice(const uint8_t dst[3], const char *label, CoverKind kind, bool lowPower,
                  const char *customShort = nullptr);
bool removeDevice(const uint8_t dst[3]);
bool setForceSetup(bool enable);
bool consumeForceSetup();
bool setForceOta(bool enable, bool forceInstall = false);
bool consumeForceOta(bool &forceInstallOut);
bool generateRandomKeyAndSrc();

}  // namespace iohc_store
