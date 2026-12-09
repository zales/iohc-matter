#pragma once
// Heltec Wireless Paper 2.13" E-Ink UI + PRG button gesture engine.
// Zero dynamic String allocations in render/hash/loop paths; thread-safe markDirty().

#include <stddef.h>
#include <stdint.h>

// Zero-heap fixed-buffer hooks implemented by main.cpp
extern bool appIsSetupMode();
extern void appGetSetupApSsid(char *out, size_t outSize);
extern void appGetSetupApPass(char *out, size_t outSize);
extern void appGetSetupQrPayload(char *out, size_t outSize);
extern void appRequestSetupMode();
extern void appRequestMatterMode();
extern uint32_t appGetUptimeSec();
extern uint32_t appGetFreeHeapKb();
extern bool matterIsCommissioned();
extern bool matterIsConnected();
extern bool matterIsStackStarted();
extern uint8_t matterGetFabricCount();
extern void matterGetQrPayload(char *out, size_t outSize);
extern void matterGetManualCode(char *out, size_t outSize);
extern void matterGetIpStr(char *out, size_t outSize);
extern bool wifiHasCredentials();
extern bool wifiIsConnected();
extern void wifiGetSsid(char *out, size_t outSize);
extern int wifiGetRssi();
extern void matterRequestDecommission();

namespace heltec_ui {

bool begin();
void loop();
void markDirty(bool immediate = false, bool fullRefresh = false);
bool isReady();
const char *getPanelName();
void drawOtaProgress(const char *title, const char *detail, int pct);

}  // namespace heltec_ui
