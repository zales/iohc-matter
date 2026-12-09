#pragma once
// Captive Portal + Mobile-First Web Onboarding, Live Status & Control UI for iohc-matter.
// Runs ONLY in Setup Mode (when Matter stack is NOT started -> ~200 KB free DRAM).
// Protected by a per-boot random 8-char WPA2-PSK password embedded in the E-Ink Wi-Fi QR code.

#include <stddef.h>

namespace setup_portal {

using StateChangedCb = void (*)();

void setStateChangedCallback(StateChangedCb cb);
bool begin();
void loop();
bool isActive();

void getApSsid(char *out, size_t outSize);
void getApPass(char *out, size_t outSize);
void getWifiQrPayload(char *out, size_t outSize);

}  // namespace setup_portal
