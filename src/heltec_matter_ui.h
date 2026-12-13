#pragma once
// Heltec Wireless Paper 2.13" E-Ink UI + PRG button gesture engine.
// Zero dynamic String allocations in render/hash/loop paths; thread-safe markDirty().

#include <stddef.h>
#include <stdint.h>

namespace heltec_ui {

bool begin();
void loop();
void markDirty(bool immediate = false, bool fullRefresh = false);
bool isReady();
const char *getPanelName();
void drawOtaProgress(const char *title, const char *detail, int pct);

}  // namespace heltec_ui
