// iohc-matter: Native Matter-over-Wi-Fi Bridge for Somfy io-homecontrol 2W Blinds
// Target: Heltec Wireless Paper v1.1 / v1.1.1 / v1.2 (ESP32-S3FN8, 8 MB Flash, no PSRAM)
// Architecture:
//   - Two-phase boot (0 B Captive Portal RAM overhead in Matter Bridge mode; WPA2-PSK in Setup mode)
//   - Dedicated FreeRTOS RF task (iohc_rf) -> PRG button, E-Ink & Serial never block on RF retries
//   - Hardware Task Watchdog (30 s TWDT) supervising both loopTask and iohc_rf
//   - Zero dynamic String allocations in steady-state loop() / UI paths

#include <Arduino.h>
#include <esp_wifi.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <string.h>
#include <stdio.h>
#include "board_config.h"
#include "application.h"
#include "radio_startup.h"
#include "iohc_store.h"
#include "iohc_rf.h"
#include "setup_portal.h"
#include "heltec_matter_ui.h"
#include "http_ota.h"
#include "ota_gate.h"
#include "serial_console.h"
#include "firmware_version.h"
#include "matter_bridge.h"
#include "wifi_station.h"

static constexpr uint32_t TWDT_TIMEOUT_MS = 30000UL;
static constexpr const char *TZ_EUROPE_PRAGUE = "CET-1CEST,M3.5.0/2,M10.5.0/3";

static bool inSetupMode = false;
static bool rfTaskStarted = false;
static iohc_rf::RadioStartup radioStartup;
static bool initialPollPending = true;
static uint32_t bootMs = 0;
static bool lastWifiConnState = false;
static bool matterBootDone = false;
static uint32_t matterStartedMs = 0;
static bool sntpStarted = false;
static uint32_t lastNightlyCheckMs = 0;
static uint16_t nightlyJitterSec = 0;

static void configureWatchdog() {
  esp_task_wdt_config_t cfg{};
  cfg.timeout_ms = TWDT_TIMEOUT_MS;
  cfg.idle_core_mask = 0;
  cfg.trigger_panic = true;
  if (esp_task_wdt_reconfigure(&cfg) == ESP_ERR_INVALID_STATE) {
    esp_task_wdt_init(&cfg);
  }
  esp_task_wdt_add(nullptr);
}

static void startSntpOnce() {
  if (sntpStarted) return;
  sntpStarted = true;
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  nightlyJitterSec = (uint16_t)(mac[5] % 180);  // Spread fleet across 01:00:00..01:02:59
  configTzTime(TZ_EUROPE_PRAGUE, "pool.ntp.org", "time.google.com");
}

bool getLocalTimeValid(struct tm &out) {
  time_t now = time(nullptr);
  if (now < 1735689600) return false;  // Before 2025-01-01 -> SNTP not synced yet
  localtime_r(&now, &out);
  return (out.tm_year + 1900) >= 2025;
}

static void serviceNightlyOta() {
  if (!iohc_store::autoOtaEnabled || !iohc_store::otaManifestUrl[0]) return;
  if (!wifiIsConnected() || !matterBootDone) return;
  uint32_t nowMs = millis();
  if ((nowMs - bootMs) < 60000UL) return;  // Never trigger during first minute after boot
  if ((nowMs - lastNightlyCheckMs) < 10000UL) return;
  lastNightlyCheckMs = nowMs;

  struct tm ti{};
  if (!getLocalTimeValid(ti)) return;
  uint32_t today = nightlyOtaDay(ti, nightlyJitterSec, iohc_store::lastOtaCheckDay);
  if (!today) return;

  // Don't interrupt if any blind is currently moving
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t cnt = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  for (uint8_t i = 0; i < cnt; i++) {
    if (snap[i].state == iohc_rf::MotorState::Moving) return;
  }

  if (!otaGate.acquire(OtaGate::Owner::Restart)) return;
  // Persist today's date BEFORE rebooting so an up-to-date check never loops
  uint32_t previousDay = iohc_store::lastOtaCheckDay;
  if (!iohc_store::saveLastOtaCheckDay(today) || !iohc_store::setForceOta(true, false)) {
    if (iohc_store::lastOtaCheckDay == today && !iohc_store::saveLastOtaCheckDay(previousDay))
      Serial.println("[OTA] Cannot restore last check date");
    otaGate.release(OtaGate::Owner::Restart);
    Serial.println("[OTA] Cannot persist nightly OTA request; reboot cancelled");
    return;
  }
  Serial.printf("{\"evt\":\"nightly_ota\",\"day\":%lu,\"time\":\"%02d:%02d:%02d\",\"rebooting\":true}\n",
                (unsigned long)today, ti.tm_hour, ti.tm_min, ti.tm_sec);
  delay(200);
  ESP.restart();
}

// ---------------------------------------------------------------------------
// Zero-heap fixed-buffer hooks used by heltec_matter_ui.cpp
// ---------------------------------------------------------------------------
bool appIsSetupMode() { return inSetupMode; }
void appGetSetupApSsid(char *out, size_t outSize) { setup_portal::getApSsid(out, outSize); }
void appGetSetupApPass(char *out, size_t outSize) { setup_portal::getApPass(out, outSize); }
void appGetSetupQrPayload(char *out, size_t outSize) { setup_portal::getWifiQrPayload(out, outSize); }

bool appReserveRestart() {
  if (otaGate.acquire(OtaGate::Owner::Restart)) return true;
  Serial.println("{\"ok\":false,\"err\":\"ota_busy\"}");
  return false;
}

static void requestMode(bool setupMode) {
  if (!appReserveRestart()) return;
  if (!iohc_store::setForceSetup(setupMode)) {
    otaGate.release(OtaGate::Owner::Restart);
    Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
    return;
  }
  Serial.printf("{\"evt\":\"mode\",\"next\":\"%s\",\"rebooting\":true}\n", setupMode ? "setup" : "matter");
  delay(200);
  ESP.restart();
}

void appRequestSetupMode() { requestMode(true); }
void appRequestMatterMode() { requestMode(false); }

uint32_t appGetUptimeSec() { return (millis() - bootMs) / 1000UL; }
uint32_t appGetFreeHeapKb() { return (uint32_t)(ESP.getFreeHeap() / 1024UL); }

static void ensureRfTask() {
  rfTaskStarted = radioStartup.service(millis(), true, iohc_rf::begin, iohc_rf::startTask);
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 500) delay(10);
  esp_log_level_set("*", ESP_LOG_INFO);
  bootMs = millis();

  // 0. Configure 30 s hardware Task Watchdog (supervises loopTask + iohc_rf task)
  configureWatchdog();

  // 1. Load persistent configuration (Wi-Fi, Somfy 2W key/src, OTA URL, dynamic device list)
  iohc_store::loadAll();

  // 1b. Dedicated Lightweight HTTP/HTTPS OTA Mode (~147 KB free DRAM — neither Matter nor Portal loaded!)
  bool forceOtaInstall = false;
  if (iohc_store::consumeForceOta(forceOtaInstall) && wifiHasCredentials() && iohc_store::otaManifestUrl[0]) {
    boardPreRadioInit();
    heltec_ui::begin();
    heltec_ui::drawOtaProgress("HTTP/HTTPS OTA", "Connecting to Wi-Fi...", 0);
    startWifiSta(true);
    uint32_t wStart = millis();
    while (!wifiIsConnected() && (millis() - wStart) < 20000UL) {
      esp_task_wdt_reset();
      serviceWifiReconnect();
      delay(50);
    }
    if (wifiIsConnected()) {
      char otaIp[20];
      matterGetIpStr(otaIp, sizeof(otaIp));
      wifi_ap_record_t ap{};
      if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        Serial.printf("[HTTP OTA] Wi-Fi connected! IP=%s rssi=%d dBm ch=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
                      otaIp, (int)ap.rssi, (unsigned)ap.primary,
                      ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
      } else {
        Serial.printf("[HTTP OTA] Wi-Fi connected! IP=%s\n", otaIp);
      }
      // Brief settle delay for router ARP/DNS before opening TLS
      for (int i = 0; i < 10; i++) {
        esp_task_wdt_reset();
        delay(50);
      }
      http_ota::runUpdate(iohc_store::otaManifestUrl, FW_VERSION_NUM, forceOtaInstall,
                          heltec_ui::drawOtaProgress);
    } else {
      Serial.println("[HTTP OTA] Wi-Fi connect timeout — returning to Matter mode.");
      heltec_ui::drawOtaProgress("OTA ERROR", "Wi-Fi connect timeout", -1);
    }
    delay(2500);
    ESP.restart();
    return;
  }

  // 2. Initialize 868 MHz Somfy io-homecontrol radio hardware
  // (Defer starting the 4 KB FreeRTOS RF task in Matter mode until after BLE RAM reclaim
  //  so Matter.begin() / CASEServer has maximum contiguous DRAM headroom!)
  iohc_rf::setStatusCallback(handleBlindRfStatus);
  iohc_rf::setKeyExtractedCallback([]() { heltec_ui::markDirty(true, false); });
  boardPreRadioInit();
  iohc_rf::reloadFromStore();
  radioStartup.service(millis(), false, iohc_rf::begin, iohc_rf::startTask);

  // 3. Determine whether to boot into Captive Portal Setup Mode or Production Matter Bridge Mode
  bool forcedSetup = iohc_store::consumeForceSetup();
  bool needsOnboarding = !wifiHasCredentials() || !iohc_rf::hasKey() || !iohc_store::deviceCount;
  inSetupMode = forcedSetup || needsOnboarding;

  if (inSetupMode) {
    ensureRfTask();
    setup_portal::setStateChangedCallback([]() { heltec_ui::markDirty(true, false); });
    setup_portal::begin();
    heltec_ui::begin();
    heltec_ui::markDirty(true, true);
    heltec_ui::loop();
    printStatus();
    return;
  }

  // 4. Production Matter Bridge Mode (0 bytes used by Captive Portal)
  // Keep E-Ink heap buffers unallocated until AFTER Matter.begin() + BLE RAM reclaim
  // so CASEServer::PrepareForSessionEstablishment() has maximum DRAM headroom!
  startWifiSta();
  uint32_t wStart = millis();
  while (!wifiIsConnected() && (millis() - wStart) < 15000UL) {
    esp_task_wdt_reset();
    pumpSerial();
    serviceWifiReconnect();
    delay(50);
  }

  if (wifiIsConnected()) {
    lastWifiConnState = true;
    startSntpOnce();
    char ip[20];
    matterGetIpStr(ip, sizeof(ip));
    Serial.printf("[WIFI] Connected! IP=%s\n", ip);
    delay(400);
    esp_task_wdt_reset();
    startMatterStack();
    matterBootDone = matterIsStackStarted();
    matterStartedMs = millis();
  } else {
    Serial.println("[WIFI] Still connecting in background (hold PRG 2s for Setup Portal)...");
    heltec_ui::begin();
    heltec_ui::markDirty(true, true);
    heltec_ui::loop();
  }

  printStatus();
}

void loop() {
  esp_task_wdt_reset();
  pumpSerial();

  if (inSetupMode) {
    ensureRfTask();
    setup_portal::loop();
    heltec_ui::loop();
    delay(2);
    return;
  }

  if (wifiHasCredentials()) {
    serviceWifiReconnect();
    bool connectedNow = wifiIsConnected();
    if (connectedNow && !matterBootDone) {
      lastWifiConnState = true;
      startSntpOnce();
      char ip[20];
      matterGetIpStr(ip, sizeof(ip));
      Serial.printf("[WIFI] Connected! IP=%s — starting Matter...\n", ip);
      delay(400);
      esp_task_wdt_reset();
      startMatterStack();
      matterBootDone = matterIsStackStarted();
      matterStartedMs = millis();
      heltec_ui::markDirty(true, true);
      printStatus();
    } else if (connectedNow != lastWifiConnState) {
      lastWifiConnState = connectedNow;
      heltec_ui::markDirty(true, false);
      printStatus();
    }
  }

  if (matterBootDone && (matterBleReleased() || (millis() - matterStartedMs) > 6000UL)) {
    ensureRfTask();
    if (!heltec_ui::isReady()) {
      heltec_ui::begin();
      heltec_ui::markDirty(true, true);
    }
  }

  static uint32_t lastInitialPollAttemptMs = 0;
  if (initialPollPending && rfTaskStarted && iohc_rf::hasKey() && iohc_rf::getBlindCount() > 0 &&
      (millis() - matterStartedMs) > 2500UL && millis() - lastInitialPollAttemptMs >= 1000UL) {
    lastInitialPollAttemptMs = millis();
    initialPollPending = !iohc_rf::enqueueSceneAll("poll");
  }

  if (serviceMatter()) printStatus();

  heltec_ui::loop();
  serviceNightlyOta();
  delay(2);
}
