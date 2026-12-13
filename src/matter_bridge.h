#pragma once

#include <stddef.h>
#include <stdint.h>

extern bool matterIsCommissioned();
extern bool matterIsConnected();
extern bool matterIsStackStarted();
extern uint8_t matterGetFabricCount();
extern void matterGetQrPayload(char *out, size_t outSize);
extern void matterGetManualCode(char *out, size_t outSize);
extern void matterRequestDecommission();
void startMatterStack();
void handleBlindRfStatus(uint8_t idx);
bool matterBleReleased();
bool serviceMatter();
