#pragma once
// Native Matter OTA Software Update Requestor for Heltec Wireless Paper (ESP32-S3).
// Exposes OtaSoftwareUpdateRequestor (Server, 0x002A) + OtaSoftwareUpdateProvider (Client, 0x0029)
// on Root Node Endpoint 0 so Home Assistant's built-in Matter OTA Provider can push .ota updates
// over Matter BDX with SHA-256 verification and automatic ESP32 bootloader rollback protection.

#include <stdint.h>

namespace matter_ota {

// Call right after Matter.initNode() and BEFORE Matter.begin() to attach OTA clusters to Endpoint 0.
bool addClustersBeforeBegin();

// Call right after Matter.begin() to start DefaultOTARequestor, BDXDownloader, and EspOtaImageProcessor.
// Automatically confirms pending-verify OTA images once Matter is up and notifies the OTA Provider.
bool startAfterBegin();

// Trigger an immediate OTA QueryImage against configured default Matter OTA providers.
bool triggerImmediateQuery();

// True while a Matter BDX OTA firmware download is actively in progress.
bool isUpdating();

// Download progress percentage (0..100) while updating.
uint8_t getProgressPct();

}  // namespace matter_ota
