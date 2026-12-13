#pragma once

#include <stddef.h>
#include <stdint.h>

extern void matterGetIpStr(char *out, size_t outSize);
extern bool wifiHasCredentials();
extern bool wifiIsConnected();
extern void wifiGetSsid(char *out, size_t outSize);
extern int wifiGetRssi();
void startWifiSta(bool otaMode = false);
void serviceWifiReconnect();
