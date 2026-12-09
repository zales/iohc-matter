#pragma once
// Lightweight HTTP/HTTPS OTA updater for Heltec Wireless Paper (no PSRAM).
// Runs in a dedicated pre-Matter OTA boot mode (~220 KB free DRAM) so full TLS
// (Mozilla CA bundle via esp_crt_bundle_attach + GitHub Releases redirects) and
// SHA-256 firmware verification run with huge memory headroom and automatic rollback.

#include <stdint.h>

namespace http_ota {

enum class Result : uint8_t {
  UPDATED_REBOOTING = 0,
  UP_TO_DATE = 1,
  ERR_NO_URL = 2,
  ERR_MANIFEST_HTTP = 3,
  ERR_MANIFEST_PARSE = 4,
  ERR_DOWNLOAD = 5,
  ERR_SHA256 = 6,
  ERR_FLASH = 7,
};

using ProgressCb = void (*)(const char *title, const char *detail, int pct);

// Fetches manifestUrl, compares version (unless forceInstall), downloads firmware.bin
// with SHA-256 verification into the inactive OTA partition, sets boot partition, and returns.
Result runUpdate(const char *manifestUrl, uint32_t currentVersion, bool forceInstall, ProgressCb cb = nullptr);

// Call once after normal Matter Bridge startup succeeds to confirm a pending-verify OTA image.
void confirmRunningImageIfPending();

}  // namespace http_ota
