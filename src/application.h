#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

bool appIsSetupMode();
bool appReserveRestart();
void appGetSetupApSsid(char *out, size_t outSize);
void appGetSetupApPass(char *out, size_t outSize);
void appGetSetupQrPayload(char *out, size_t outSize);
void appRequestSetupMode();
void appRequestMatterMode();
uint32_t appGetUptimeSec();
uint32_t appGetFreeHeapKb();
bool getLocalTimeValid(struct tm &out);
