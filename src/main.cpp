// iohc-matter: Native Matter-over-Wi-Fi Bridge for Somfy io-homecontrol 2W Blinds
// Target: Heltec Wireless Paper v1.1 / v1.1.1 / v1.2 (ESP32-S3FN8, 8 MB Flash, no PSRAM)
// Architecture:
//   - Two-phase boot (0 B Captive Portal RAM overhead in Matter Bridge mode; WPA2-PSK in Setup mode)
//   - Dedicated FreeRTOS RF task (iohc_rf) -> PRG button, E-Ink & Serial never block on RF retries
//   - Hardware Task Watchdog (30 s TWDT) supervising both loopTask and iohc_rf
//   - Zero dynamic String allocations in steady-state loop() / UI paths

#include <Arduino.h>
#include <atomic>
#include <Matter.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <string.h>
#include <stdio.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"
#include "setup_portal.h"
#include "heltec_matter_ui.h"
#include "matter_ota.h"
#include "http_ota.h"

static constexpr const char *FW_VERSION = "iohc-matter-2.0.3";
static constexpr uint32_t FW_VERSION_NUM = 203;
static constexpr uint32_t TWDT_TIMEOUT_MS = 30000UL;
static constexpr const char *TZ_EUROPE_PRAGUE = "CET-1CEST,M3.5.0/2,M10.5.0/3";
static constexpr int NIGHTLY_OTA_HOUR = 1;  // 01:00 local time (Europe/Prague)

// Up to 16 dynamic Matter WindowCovering endpoints (only blindCount endpoints are initialized).
static MatterWindowCovering matterBlinds[iohc_rf::MAX_BLINDS];
static const MatterWindowCovering::PositionCalibration CALIB_PCT = {.open = 0, .closed = 100};

static bool inSetupMode = false;
static bool inOtaMode = false;
static std::atomic_bool matterSyncNeeded[iohc_rf::MAX_BLINDS]{};
static volatile bool matterStateEvent = false;
static thread_local bool syncingFromRf = false;
static bool skipStopLift[iohc_rf::MAX_BLINDS] = {};
static bool rfTaskStarted = false;
static uint32_t lastRfStartAttemptMs = 0;
static volatile bool decommissionPending = false;
static volatile uint8_t cachedFabricCount = 0;
static bool initialPollPending = true;
static uint32_t bootMs = 0;

// Compact ESP-IDF Wi-Fi STA state (tuned for ESP32-S3 internal DRAM without PSRAM)
static esp_netif_t *staNetif = nullptr;
static bool wifiBeginCalled = false;
static volatile bool staGotIp = false;
static bool lastWifiConnState = false;
static bool matterBootDone = false;
static volatile bool bleRamReclaimed = false;
static uint32_t matterStartedMs = 0;
static volatile uint32_t wifiReconnectAtMs = 0;
static volatile uint32_t wifiBackoffMs = 1000UL;
static bool sntpStarted = false;
static uint32_t lastNightlyCheckMs = 0;
static uint16_t nightlyJitterSec = 0;

// Cached Matter onboarding codes (populated once after Matter.begin() -> zero heap in loop/UI)
static char cachedManualCode[24] = "";
static char cachedQrPayload[64] = "";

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

static void onStaWifiEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT) {
    if (id == WIFI_EVENT_STA_START) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      esp_wifi_connect();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
      esp_wifi_set_ps(WIFI_PS_NONE);
      wifiReconnectAtMs = 0;
      wifiBackoffMs = 1000UL;
      if (staNetif && !inOtaMode) esp_netif_create_ip6_linklocal(staNetif);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
      staGotIp = false;
      wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
      uint32_t delayMs = wifiBackoffMs;
      wifiReconnectAtMs = (millis() + delayMs) | 1UL;
      wifiBackoffMs = (delayMs < 15000UL) ? min(delayMs * 2UL, 15000UL) : 15000UL;
      Serial.printf("[WIFI] Disconnected (reason=%u), retry in %lums...\n",
                    ev ? (unsigned)ev->reason : 0, (unsigned long)delayMs);
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    staGotIp = true;
    wifiReconnectAtMs = 0;
    wifiBackoffMs = 1000UL;
  }
}

static void serviceWifiReconnect() {
  uint32_t due = wifiReconnectAtMs;
  if (due != 0 && (int32_t)(millis() - due) >= 0) {
    wifiReconnectAtMs = 0;
    esp_wifi_connect();
  }
}

static void startSntpOnce() {
  if (sntpStarted) return;
  sntpStarted = true;
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  nightlyJitterSec = (uint16_t)(mac[5] % 180);  // Spread fleet across 01:00:00..01:02:59
  configTzTime(TZ_EUROPE_PRAGUE, "pool.ntp.org", "time.google.com");
}

static bool getLocalTimeValid(struct tm &out) {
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
  if (ti.tm_hour != NIGHTLY_OTA_HOUR || ti.tm_min >= 10) return;
  if ((uint16_t)(ti.tm_min * 60 + ti.tm_sec) < nightlyJitterSec) return;

  uint32_t today = (uint32_t)(ti.tm_year + 1900) * 10000UL +
                   (uint32_t)(ti.tm_mon + 1) * 100UL +
                   (uint32_t)ti.tm_mday;
  if (iohc_store::lastOtaCheckDay == today) return;

  // Don't interrupt if any blind is currently moving
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t cnt = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  for (uint8_t i = 0; i < cnt; i++) {
    if (snap[i].state == 4) return;
  }

  // Persist today's date BEFORE rebooting so an up-to-date check never loops
  if (!iohc_store::saveLastOtaCheckDay(today) || !iohc_store::setForceOta(true, false)) {
    Serial.println("[OTA] Cannot persist nightly OTA request; reboot cancelled");
    return;
  }
  Serial.printf("{\"evt\":\"nightly_ota\",\"day\":%lu,\"time\":\"%02d:%02d:%02d\",\"rebooting\":true}\n",
                (unsigned long)today, ti.tm_hour, ti.tm_min, ti.tm_sec);
  delay(200);
  ESP.restart();
}

static void startWifiSta() {
  if (!iohc_store::wifiSsid[0] || wifiBeginCalled) return;
  wifiBeginCalled = true;

  esp_netif_init();
  esp_event_loop_create_default();
  staNetif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!staNetif) staNetif = esp_netif_create_default_wifi_sta();

  esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onStaWifiEvent, nullptr, nullptr);
  esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onStaWifiEvent, nullptr, nullptr);

  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT) {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.static_rx_buf_num = 4;
    cfg.dynamic_rx_buf_num = 8;
    cfg.dynamic_tx_buf_num = 8;
    cfg.cache_tx_buf_num = 4;
    cfg.rx_ba_win = 6;
    esp_err_t wi = esp_wifi_init(&cfg);
    if (wi != ESP_OK) {
      Serial.printf("[WIFI] compact init failed (%d), retrying default\n", (int)wi);
      wifi_init_config_t defCfg = WIFI_INIT_CONFIG_DEFAULT();
      esp_wifi_init(&defCfg);
    }
  }

  wifi_config_t wcfg{};
  memcpy(wcfg.sta.ssid, iohc_store::wifiSsid, strlen(iohc_store::wifiSsid));
  memcpy(wcfg.sta.password, iohc_store::wifiPass, strlen(iohc_store::wifiPass));
  wcfg.sta.threshold.authmode = iohc_store::wifiPass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  wcfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  wcfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

  Serial.printf("[WIFI] Connecting to '%s' (compact esp_wifi STA)...\n", iohc_store::wifiSsid);
  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_set_config(WIFI_IF_STA, &wcfg);
  esp_wifi_start();
  esp_wifi_set_ps(WIFI_PS_NONE);
}

static void urlDecodeBuf(const char *in, char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  size_t o = 0;
  auto hexv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; in && in[i] && o + 1 < outSize; i++) {
    if (in[i] == '%' && in[i + 1] && in[i + 2]) {
      int hi = hexv(in[i + 1]), lo = hexv(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[o++] = (char)((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out[o++] = in[i];
  }
  out[o] = '\0';
}

static void refreshMatterOnboardingCache() {
  if (!Matter.isStackStarted()) {
    cachedManualCode[0] = '\0';
    cachedQrPayload[0] = '\0';
    return;
  }
  String mc = Matter.getManualPairingCode();
  snprintf(cachedManualCode, sizeof(cachedManualCode), "%s", mc.c_str());

  String url = Matter.getOnboardingQRCodeUrl();
  int idx = url.indexOf("data=");
  if (idx >= 0) {
    urlDecodeBuf(url.c_str() + idx + 5, cachedQrPayload, sizeof(cachedQrPayload));
  } else {
    cachedQrPayload[0] = '\0';
  }
}

// ---------------------------------------------------------------------------
// Zero-heap fixed-buffer hooks used by heltec_matter_ui.cpp
// ---------------------------------------------------------------------------
bool appIsSetupMode() { return inSetupMode; }
void appGetSetupApSsid(char *out, size_t outSize) { setup_portal::getApSsid(out, outSize); }
void appGetSetupApPass(char *out, size_t outSize) { setup_portal::getApPass(out, outSize); }
void appGetSetupQrPayload(char *out, size_t outSize) { setup_portal::getWifiQrPayload(out, outSize); }

void appRequestSetupMode() {
  if (!iohc_store::setForceSetup(true)) {
    Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
    return;
  }
  Serial.println("{\"evt\":\"mode\",\"next\":\"setup\",\"rebooting\":true}");
  delay(200);
  ESP.restart();
}

void appRequestMatterMode() {
  if (!iohc_store::setForceSetup(false)) {
    Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
    return;
  }
  Serial.println("{\"evt\":\"mode\",\"next\":\"matter\",\"rebooting\":true}");
  delay(200);
  ESP.restart();
}

bool wifiHasCredentials() { return iohc_store::wifiSsid[0] != '\0'; }
bool wifiIsConnected() { return !inSetupMode && staGotIp; }
void wifiGetSsid(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", iohc_store::wifiSsid);
}
int wifiGetRssi() {
  wifi_ap_record_t ap{};
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.rssi;
  return -100;
}
uint32_t appGetUptimeSec() { return (millis() - bootMs) / 1000UL; }
uint32_t appGetFreeHeapKb() { return (uint32_t)(ESP.getFreeHeap() / 1024UL); }
uint8_t matterGetFabricCount() { return cachedFabricCount; }

bool matterIsStackStarted() { return Matter.isStackStarted(); }
bool matterIsCommissioned() { return Matter.isStackStarted() && Matter.isDeviceCommissioned(); }
bool matterIsConnected() { return Matter.isStackStarted() && Matter.isDeviceConnected(); }

void matterGetManualCode(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", cachedManualCode);
}

void matterGetQrPayload(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", cachedQrPayload);
}

void matterGetIpStr(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  out[0] = '\0';
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!netif) return;
  esp_netif_ip_info_t ip{};
  if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) return;
  snprintf(out, outSize, IPSTR, IP2STR(&ip.ip));
}

void matterRequestDecommission() { decommissionPending = true; }

// Called from iohc_rf FreeRTOS task when a blind reports new physical state over 868 MHz.
static void handleBlindRfStatus(uint8_t idx) {
  if (idx >= iohc_rf::MAX_BLINDS) return;
  matterSyncNeeded[idx] = true;
  heltec_ui::markDirty(false, false);
}

// Push physical RF blind state -> Matter WindowCovering attributes.
// Convention: Matter 0% = fully OPEN (0), 100% = fully CLOSED (10000).
//             iohc_rf.pos / tilt uses HA open% (100 = open, 0 = closed).
static void pushBlindStateToMatter(uint8_t idx) {
  if (!Matter.isStackStarted()) return;
  iohc_rf::BlindInfo b{};
  if (!iohc_rf::getBlindSnapshot(idx, b)) return;
  bool hasTilt = (b.kind == (uint8_t)iohc_store::CoverKind::VENETIAN_TILT);

  Serial.printf("[MATTER SYNC] idx=%u (%s) st=%u pos=%d target=%d tilt=%d rssi=%.1f\n",
                idx, b.name, b.state, b.pos, b.targetPos, b.tilt, b.rssi);

  syncingFromRf = true;

  static bool offline[iohc_rf::MAX_BLINDS] = {};
  bool lostContact = !b.seen;
  if (offline[idx] != lostContact) {
    namespace Info = chip::app::Clusters::BridgedDeviceBasicInformation;
    auto reachable = esp_matter_bool(b.seen);
    if (matterBlinds[idx].updateAttributeVal(Info::Id, Info::Attributes::Reachable::Id, &reachable))
      offline[idx] = lostContact;
    else
      Serial.printf("[MATTER] Reachable update failed idx=%u\n", idx);
  }

  if (b.pos >= 0) {
    uint16_t lift100ths = (uint16_t)((100 - b.pos) * 100);
    // Sync Arduino-ESP32's C++ cache with the real non-volatile Matter attribute first
    (void)matterBlinds[idx].getCurrentLiftPercent100ths();
    matterBlinds[idx].setCurrentLiftPercent100ths(lift100ths);
    if (b.state != 4) {
      matterBlinds[idx].setTargetLiftPercent100ths(lift100ths);
    } else if (b.targetPos >= 0) {
      matterBlinds[idx].setTargetLiftPercent100ths((uint16_t)((100 - b.targetPos) * 100));
    }
  }
  if (hasTilt && b.tilt >= 0) {
    uint16_t tilt100ths = (uint16_t)((100 - b.tilt) * 100);
    (void)matterBlinds[idx].getCurrentTiltPercent100ths();
    matterBlinds[idx].setCurrentTiltPercent100ths(tilt100ths);
    if (b.state != 4) {
      matterBlinds[idx].setTargetTiltPercent100ths(tilt100ths);
    }
  }

  if (b.state == 4) {
    bool liftMoving = (b.targetPos >= 0 && b.pos >= 0 && b.targetPos != b.pos);
    bool tiltMoving = (hasTilt && b.targetTilt >= 0 && b.tilt >= 0 && b.targetTilt != b.tilt);
    if (liftMoving || !tiltMoving) {
      auto dir = (b.targetPos >= 0 && b.pos >= 0 && b.targetPos < b.pos)
                     ? MatterWindowCovering::MOVING_DOWN_OR_CLOSE
                     : MatterWindowCovering::MOVING_UP_OR_OPEN;
      matterBlinds[idx].setOperationalState(MatterWindowCovering::LIFT, dir);
      if (hasTilt) {
        matterBlinds[idx].setOperationalState(MatterWindowCovering::TILT, MatterWindowCovering::STALL);
      }
    } else {
      auto tdir = (b.targetTilt < b.tilt)
                      ? MatterWindowCovering::MOVING_DOWN_OR_CLOSE
                      : MatterWindowCovering::MOVING_UP_OR_OPEN;
      matterBlinds[idx].setOperationalState(MatterWindowCovering::LIFT, MatterWindowCovering::STALL);
      matterBlinds[idx].setOperationalState(MatterWindowCovering::TILT, tdir);
    }
  } else {
    matterBlinds[idx].setOperationalState(MatterWindowCovering::LIFT, MatterWindowCovering::STALL);
    if (hasTilt) {
      matterBlinds[idx].setOperationalState(MatterWindowCovering::TILT, MatterWindowCovering::STALL);
    }
    matterBlinds[idx].setOperationalStatus(0);
  }

  syncingFromRf = false;
}

static MatterWindowCovering::WindowCoveringType_t coverKindToMatterType(uint8_t kind) {
  switch ((iohc_store::CoverKind)kind) {
    case iohc_store::CoverKind::ROLLER_LIFT:    return MatterWindowCovering::ROLLERSHADE;
    case iohc_store::CoverKind::EXTERIOR_SHADE: return MatterWindowCovering::ROLLERSHADE_EXTERIOR;
    case iohc_store::CoverKind::VENETIAN_TILT:
    default:                                    return MatterWindowCovering::BLIND_LIFT_AND_TILT;
  }
}

static void startMatterStack() {
  if (Matter.isStackStarted()) return;
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  if (bCount == 0) {
    Serial.println("[MATTER] Cannot start with 0 configured devices.");
    return;
  }

  Matter.selectNetwork(MATTER_NETWORK_WIFI, true);
  Matter.onBLEMemoryReleased([]() {
    bleRamReclaimed = true;
    Serial.printf("[DIAG] BLE RAM reclaimed! freeHeap=%u maxBlock=%u\n",
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  });

  Matter.onEvent([](matterEvent_t ev, const chip::DeviceLayer::ChipDeviceEvent *raw) {
    (void)raw;
    const char *name = "OTHER";
    switch (ev) {
      case MATTER_WIFI_CONNECTIVITY_CHANGE: name = "WIFI_CONN"; break;
      case MATTER_INTERFACE_IP_ADDRESS_CHANGED: name = "IP_CHANGED"; break;
      case MATTER_COMMISSIONING_SESSION_STARTED: name = "COMM_START"; break;
      case MATTER_COMMISSIONING_SESSION_STOPPED: name = "COMM_STOP"; break;
      case MATTER_COMMISSIONING_WINDOW_OPEN: name = "WIN_OPEN"; break;
      case MATTER_COMMISSIONING_WINDOW_CLOSED: name = "WIN_CLOSED"; break;
      case MATTER_COMMISSIONING_COMPLETE: name = "COMM_COMPLETE"; break;
      case MATTER_FAIL_SAFE_TIMER_EXPIRED: name = "FAILSAFE_EXPIRED"; break;
      case MATTER_DNSSD_INITIALIZED: name = "DNSSD_INIT"; break;
      case MATTER_SERVER_READY: name = "SERVER_READY"; break;
      case MATTER_SECURE_SESSION_ESTABLISHED: name = "SESSION_OK"; break;
      case MATTER_FABRIC_COMMITTED: name = "FABRIC_COMMITTED"; break;
      case MATTER_FABRIC_REMOVED: name = "FABRIC_REMOVED"; break;
      default: break;
    }
    if (ev == MATTER_SERVER_READY || ev == MATTER_COMMISSIONING_COMPLETE ||
        ev == MATTER_FABRIC_COMMITTED || ev == MATTER_FABRIC_REMOVED) {
      cachedFabricCount = (uint8_t)chip::Server::GetInstance().GetFabricTable().FabricCount();
    }
    Serial.printf("{\"evt\":\"matter\",\"code\":%u,\"name\":\"%s\"}\n", (unsigned)ev, name);
    if (ev == MATTER_COMMISSIONING_COMPLETE || ev == MATTER_WIFI_CONNECTIVITY_CHANGE ||
        ev == MATTER_INTERFACE_IP_ADDRESS_CHANGED || ev == MATTER_FABRIC_COMMITTED ||
        ev == MATTER_FABRIC_REMOVED || ev == MATTER_SERVER_READY) {
      matterStateEvent = true;
    }
  });

  Matter.initNode();
  matter_ota::addClustersBeforeBegin();
  esp_matter::endpoint::aggregator::config_t aggCfg{};
  esp_matter::endpoint_t *aggEp = esp_matter::endpoint::aggregator::create(
      esp_matter::node::get(), &aggCfg, esp_matter::ENDPOINT_FLAG_NONE, nullptr);

  for (uint8_t i = 0; i < bCount; i++) {
    const auto &b = snap[i];
    bool hasTilt = (b.kind == (uint8_t)iohc_store::CoverKind::VENETIAN_TILT);
    auto mType = coverKindToMatterType(b.kind);

    matterBlinds[i].begin(100, hasTilt ? 100 : 0, mType, &CALIB_PCT, hasTilt ? &CALIB_PCT : nullptr);

    esp_matter::endpoint_t *ep = esp_matter::endpoint::get(esp_matter::node::get(), matterBlinds[i].getEndPointId());
    if (ep && aggEp) {
      char serHex[8];
      iohc_codec::toHexBuf(b.dst, 3, serHex, sizeof(serHex));
      esp_matter::endpoint::bridged_node::config_t bnCfg{};
      bnCfg.bridged_device_basic_information.reachable = true;
      strncpy(bnCfg.bridged_device_basic_information.unique_id, serHex,
              sizeof(bnCfg.bridged_device_basic_information.unique_id) - 1);
      esp_matter::endpoint::bridged_node::add(ep, &bnCfg);
      esp_matter::endpoint::set_parent_endpoint(ep, aggEp);

      esp_matter::cluster_t *bdbi = esp_matter::cluster::get(
          ep, chip::app::Clusters::BridgedDeviceBasicInformation::Id);
      if (bdbi) {
        using namespace esp_matter::cluster::bridged_device_basic_information::attribute;
        create_node_label(bdbi, (char *)b.label, strlen(b.label));
        create_vendor_name(bdbi, (char *)"Somfy", 5);
        create_product_name(bdbi, (char *)"io-homecontrol", 14);
        create_serial_number(bdbi, serHex, strlen(serHex));
      }

      // Fix Arduino-ESP32 default config_status=0 (which marks Operational=0 -> HA "Problem")
      esp_matter::cluster_t *wc = esp_matter::cluster::get(ep, chip::app::Clusters::WindowCovering::Id);
      if (wc) {
        esp_matter::attribute_t *cs = esp_matter::attribute::get(
            wc, chip::app::Clusters::WindowCovering::Attributes::ConfigStatus::Id);
        if (cs) {
          uint8_t cfgBits = 0x01 | 0x02 | 0x08 | (hasTilt ? 0x10 : 0x00);
          esp_matter_attr_val_t v = esp_matter_bitmap8(cfgBits);
          esp_matter::attribute::set_val(cs, &v);
        }
      }
    }

    matterBlinds[i].onStop([i]() -> bool {
      if (syncingFromRf) return true;
      // Arduino invokes the generic lift callback immediately after onStop.
      skipStopLift[i] = true;
      Serial.printf("[MATTER CB] idx=%u STOP\n", i);
      return iohc_rf::enqueueJob(i, iohc_rf::JobType::STOP);
    });
    matterBlinds[i].onGoToLiftPercentage([i](uint8_t matterClosurePct) -> bool {
      if (syncingFromRf) return true;
      if (skipStopLift[i]) {
        skipStopLift[i] = false;
        return true;
      }
      uint8_t openPct = (matterClosurePct <= 100) ? (100 - matterClosurePct) : 0;
      Serial.printf("[MATTER CB] idx=%u LIFT closure=%u%% -> open=%u%%\n", i, matterClosurePct, openPct);
      if (openPct == 100) return iohc_rf::enqueueJob(i, iohc_rf::JobType::OPEN, 100);
      if (openPct == 0) return iohc_rf::enqueueJob(i, iohc_rf::JobType::CLOSE);
      return iohc_rf::enqueueJob(i, iohc_rf::JobType::SET_POS, openPct);
    });
    if (hasTilt) {
      matterBlinds[i].onGoToTiltPercentage([i](uint8_t matterClosurePct) -> bool {
        if (syncingFromRf) return true;
        uint8_t openPct = (matterClosurePct <= 100) ? (100 - matterClosurePct) : 0;
        Serial.printf("[MATTER CB] idx=%u TILT closure=%u%% -> open=%u%%\n", i, matterClosurePct, openPct);
        return iohc_rf::enqueueJob(i, iohc_rf::JobType::SET_TILT, openPct);
      });
    }
  }

  Matter.setVendorName("Somfy IO");
  Matter.setProductName("IOHC Matter Bridge");
  Matter.setDeviceName("Somfy Bridge");
  Matter.setSoftwareVersion(FW_VERSION_NUM);
  Matter.setSoftwareVersionString(FW_VERSION);

  esp_err_t ne = esp_netif_init();
  esp_err_t ee = esp_event_loop_create_default();
  Serial.printf("[DIAG] netif=%d evloop=%d devs=%u freeHeap=%u maxBlock=%u\n",
                (int)ne, (int)ee, bCount,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  Matter.begin();
  esp_wifi_set_ps(WIFI_PS_NONE);
  if (Matter.isStackStarted()) {
    http_ota::confirmRunningImageIfPending();
    matter_ota::startAfterBegin();
    cachedFabricCount = (uint8_t)chip::Server::GetInstance().GetFabricTable().FabricCount();
    refreshMatterOnboardingCache();
  }
  Serial.printf("[DIAG] after Matter.begin: started=%d fabrics=%u freeHeap=%u maxBlock=%u\n",
                Matter.isStackStarted() ? 1 : 0, (unsigned)cachedFabricCount,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  for (uint8_t i = 0; i < bCount; i++) {
    if (snap[i].pos >= 0 || snap[i].tilt >= 0) {
      matterSyncNeeded[i] = true;
    }
  }
}

static void printStatus() {
  char srcHex[8], ip[20], escSsid[80], escOta[192], timeStr[24];
  iohc_codec::toHexBuf(iohc_rf::getSrcAddr(), 3, srcHex, sizeof(srcHex));
  matterGetIpStr(ip, sizeof(ip));
  iohc_codec::jsonEscapeBuf(iohc_store::wifiSsid, escSsid, sizeof(escSsid));
  iohc_codec::jsonEscapeBuf(iohc_store::otaManifestUrl, escOta, sizeof(escOta));
  struct tm ti{};
  if (getLocalTimeValid(ti)) {
    snprintf(timeStr, sizeof(timeStr), "%04d-%02d-%02d %02d:%02d:%02d",
             ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday, ti.tm_hour, ti.tm_min, ti.tm_sec);
  } else {
    timeStr[0] = '\0';
  }

  Serial.printf("{\"fw\":\"%s\",\"fw_ver\":%lu,\"board\":\"%s\",\"panel\":\"%s\",\"mode\":\"%s\",\"has_key\":%s,\"src\":\"%s\",\"devs\":%u,"
                "\"matter_started\":%s,\"commissioned\":%s,\"connected\":%s,\"fabrics\":%u,\"ip\":\"%s\"",
                FW_VERSION, (unsigned long)FW_VERSION_NUM, BOARD_NAME, heltec_ui::getPanelName(),
                inSetupMode ? "setup" : "matter",
                iohc_rf::hasKey() ? "true" : "false",
                srcHex, iohc_rf::getBlindCount(),
                Matter.isStackStarted() ? "true" : "false",
                matterIsCommissioned() ? "true" : "false",
                matterIsConnected() ? "true" : "false",
                (unsigned)cachedFabricCount,
                inSetupMode ? "192.168.4.1" : ip);
  Serial.printf(",\"manual_code\":\"%s\",\"qr_payload\":\"%s\",\"ota_url\":\"%s\",\"auto_ota\":%s,\"last_ota_day\":%lu,\"time\":\"%s\",\"free_heap\":%u,\"max_block\":%u",
                cachedManualCode, cachedQrPayload, escOta,
                iohc_store::autoOtaEnabled ? "true" : "false",
                (unsigned long)iohc_store::lastOtaCheckDay,
                timeStr,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (inSetupMode) {
    char ap[24], pass[16], escAp[48];
    setup_portal::getApSsid(ap, sizeof(ap));
    setup_portal::getApPass(pass, sizeof(pass));
    iohc_codec::jsonEscapeBuf(ap, escAp, sizeof(escAp));
    Serial.printf(",\"ap_ssid\":\"%s\",\"ap_pass\":\"%s\",\"extract\":\"%s\"",
                  escAp, pass, iohc_rf::getExtractStateStr());
  }
  wifi_ap_record_t apInfo{};
  int wifiRssi = (wifiIsConnected() && esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK) ? (int)apInfo.rssi : 0;
  Serial.printf(",\"epd\":%s,\"wifi_ssid\":\"%s\",\"wifi_ok\":%s,\"wifi_rssi\":%d}\n",
                heltec_ui::isReady() ? "true" : "false",
                escSsid, wifiIsConnected() ? "true" : "false", wifiRssi);
}

static void printDevices() {
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  char hex[8], escLbl[80];
  Serial.print("{\"devs\":[");
  for (uint8_t i = 0; i < bCount; i++) {
    if (i) Serial.print(',');
    const auto &b = snap[i];
    iohc_codec::toHexBuf(b.dst, 3, hex, sizeof(hex));
    iohc_codec::jsonEscapeBuf(b.label, escLbl, sizeof(escLbl));
    Serial.printf("{\"idx\":%u,\"dst\":\"%s\",\"kind\":%u,\"label\":\"%s\",\"pos\":%d,\"tilt\":%d}",
                  i, hex, b.kind, escLbl, b.pos, b.tilt);
  }
  Serial.println("]}");
}

static char *trimInPlace(char *s) {
  while (*s == ' ' || *s == '\t') s++;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) s[--len] = '\0';
  return s;
}

static void refreshConfiguredDevices() {
  // Running Matter endpoints and queued jobs must retain their boot-time indices.
  if (inSetupMode) iohc_rf::reloadFromStore();
  heltec_ui::markDirty(true, false);
}

static void handleSerialLine(char *rawLine) {
  char *line = trimInPlace(rawLine);
  if (!line[0]) return;

  if (strcmp(line, "status") == 0 || strcmp(line, "ping") == 0) { printStatus(); return; }
  if (strcmp(line, "devs") == 0) { printDevices(); return; }
  if (strcmp(line, "setup") == 0) { appRequestSetupMode(); return; }
  if (strcmp(line, "matter") == 0) { appRequestMatterMode(); return; }
  if (strcmp(line, "reboot") == 0) {
    Serial.println("{\"ok\":true,\"cmd\":\"reboot\"}");
    delay(150);
    ESP.restart();
    return;
  }
  if (strcmp(line, "poll") == 0) {
    uint8_t cnt = iohc_rf::getBlindCount();
    bool ok = iohc_rf::enqueueSceneAll("poll");
    Serial.printf("{\"ok\":%s,\"cmd\":\"poll_all\",\"count\":%u}\n", ok ? "true" : "false", ok ? cnt : 0);
    return;
  }
  if (strcmp(line, "ota_query") == 0) {
    bool ok = matter_ota::triggerImmediateQuery();
    Serial.printf("{\"ok\":%s,\"cmd\":\"ota_query\",\"fw_ver\":%lu}\n",
                  ok ? "true" : "false", (unsigned long)FW_VERSION_NUM);
    return;
  }
  if (strncmp(line, "ota_url ", 8) == 0) {
    char *url = trimInPlace(line + 8);
    if (strcmp(url, "clear") == 0) url = (char *)"";
    bool ok = iohc_store::saveOtaUrl(url);
    char escUrl[192];
    iohc_codec::jsonEscapeBuf(iohc_store::otaManifestUrl, escUrl, sizeof(escUrl));
    Serial.printf("{\"ok\":%s,\"cmd\":\"ota_url\",\"url\":\"%s\"}\n", ok ? "true" : "false", escUrl);
    return;
  }
  if (strncmp(line, "auto_ota ", 9) == 0) {
    char *v = trimInPlace(line + 9);
    bool en = (strcmp(v, "1") == 0 || strcmp(v, "on") == 0 || strcmp(v, "true") == 0);
    bool ok = iohc_store::saveAutoOta(en);
    Serial.printf("{\"ok\":%s,\"cmd\":\"auto_ota\",\"enabled\":%s}\n",
                  ok ? "true" : "false", iohc_store::autoOtaEnabled ? "true" : "false");
    return;
  }
  if (strcmp(line, "ota_update") == 0 || strcmp(line, "ota_force") == 0) {
    if (!wifiHasCredentials() || !iohc_store::otaManifestUrl[0]) {
      Serial.println("{\"ok\":false,\"err\":\"missing_wifi_or_ota_url\"}");
      return;
    }
    bool force = (strcmp(line, "ota_force") == 0);
    if (!iohc_store::setForceOta(true, force)) {
      Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    Serial.printf("{\"ok\":true,\"cmd\":\"%s\",\"rebooting\":true}\n", line);
    delay(200);
    ESP.restart();
    return;
  }
  if (strcmp(line, "decommission") == 0) {
    decommissionPending = true;
    Serial.println("{\"ok\":true,\"cmd\":\"decommission\"}");
    return;
  }
  if (strcmp(line, "gen_key") == 0) {
    if (!iohc_store::generateRandomKeyAndSrc()) {
      Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    char srcHex[8];
    iohc_codec::toHexBuf(iohc_rf::getSrcAddr(), 3, srcHex, sizeof(srcHex));
    Serial.printf("{\"ok\":true,\"cmd\":\"gen_key\",\"src\":\"%s\"}\n", srcHex);
    heltec_ui::markDirty(true, false);
    return;
  }
  if (strcmp(line, "extract") == 0) {
    iohc_rf::armKeyExtract(120000UL);
    Serial.println("{\"ok\":true,\"cmd\":\"extract\",\"window_s\":120}");
    heltec_ui::markDirty(true, false);
    return;
  }
  if (strcmp(line, "scan") == 0) {
    if (!iohc_rf::hasKey()) {
      Serial.println("{\"ok\":false,\"err\":\"no_system_key\"}");
      return;
    }
    iohc_rf::DiscoveredDevice found[iohc_store::MAX_DEVICES];
    uint8_t n = iohc_rf::scanPairedDevices(found, iohc_store::MAX_DEVICES);
    bool ok = iohc_rf::saveDiscoveredDevices(found, n);
    refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"scan\",\"found\":%u,\"total\":%u,\"reboot_required\":%s}\n",
                  ok ? "true" : "false", n, iohc_store::deviceCount, (!inSetupMode && n > 0) ? "true" : "false");
    return;
  }
  if (strcmp(line, "pair") == 0) {
    if (!iohc_rf::hasKey()) {
      Serial.println("{\"ok\":false,\"err\":\"no_system_key\"}");
      return;
    }
    iohc_rf::DiscoveredDevice d{};
    bool ok = iohc_rf::pairNewDevice(d);
    if (ok) {
      if (!iohc_rf::saveDiscoveredDevices(&d, 1)) {
        Serial.println("{\"ok\":false,\"cmd\":\"pair\",\"err\":\"device_save_failed\"}");
        return;
      }
      refreshConfiguredDevices();
      char hex[8];
      iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
      Serial.printf("{\"ok\":true,\"cmd\":\"pair\",\"dst\":\"%s\",\"reboot_required\":%s}\n",
                    hex, !inSetupMode ? "true" : "false");
    } else {
      Serial.println("{\"ok\":false,\"cmd\":\"pair\",\"err\":\"no_device\"}");
    }
    return;
  }
  if (strncmp(line, "set_key ", 8) == 0) {
    char *rest = trimInPlace(line + 8);
    char *sp = strchr(rest, ' ');
    const char *sHex = nullptr;
    if (sp) {
      *sp = '\0';
      sHex = trimInPlace(sp + 1);
      if (!sHex[0]) sHex = nullptr;
    }
    bool ok = iohc_rf::setKeyHex(rest, sHex);
    Serial.printf("{\"ok\":%s,\"cmd\":\"set_key\",\"has_key\":%s}\n",
                  ok ? "true" : "false", iohc_rf::hasKey() ? "true" : "false");
    if (ok) heltec_ui::markDirty(true, false);
    return;
  }
  if (strncmp(line, "add_dev ", 8) == 0) {
    // Usage: add_dev <6hex> <tilt|lift|awning> <label...>
    char *rest = trimInPlace(line + 8);
    char *sp1 = strchr(rest, ' ');
    if (!sp1 || (sp1 - rest) != 6) {
      Serial.println("{\"ok\":false,\"err\":\"usage: add_dev <6hex> <tilt|lift|awning> <label>\"}");
      return;
    }
    *sp1 = '\0';
    const char *dstHex = rest;
    char *afterDst = trimInPlace(sp1 + 1);
    char *sp2 = strchr(afterDst, ' ');
    const char *kindStr = afterDst;
    char defaultLbl[32];
    const char *lbl = nullptr;
    if (sp2) {
      *sp2 = '\0';
      lbl = trimInPlace(sp2 + 1);
    }
    if (!lbl || !lbl[0]) {
      snprintf(defaultLbl, sizeof(defaultLbl), "Blind %s", dstHex);
      lbl = defaultLbl;
    }
    auto kind = iohc_store::CoverKind::VENETIAN_TILT;
    if (strcmp(kindStr, "lift") == 0 || strcmp(kindStr, "roller") == 0) {
      kind = iohc_store::CoverKind::ROLLER_LIFT;
    } else if (strcmp(kindStr, "awning") == 0 || strcmp(kindStr, "exterior") == 0) {
      kind = iohc_store::CoverKind::EXTERIOR_SHADE;
    }
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex, dst, 3) &&
              iohc_store::upsertDevice(dst, lbl, kind);
    if (ok) refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"add_dev\",\"total\":%u,\"reboot_required\":%s}\n",
                  ok ? "true" : "false", iohc_store::deviceCount, (ok && !inSetupMode) ? "true" : "false");
    return;
  }
  if (strncmp(line, "del_dev ", 8) == 0) {
    char *dstHex = trimInPlace(line + 8);
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex, dst, 3) && iohc_store::removeDevice(dst);
    if (ok) refreshConfiguredDevices();
    Serial.printf("{\"ok\":%s,\"cmd\":\"del_dev\",\"total\":%u,\"reboot_required\":%s}\n",
                  ok ? "true" : "false", iohc_store::deviceCount, (ok && !inSetupMode) ? "true" : "false");
    return;
  }
  if (strncmp(line, "wifi ", 5) == 0) {
    char *rest = trimInPlace(line + 5);
    char *ssid = nullptr;
    const char *pass = "";
    if (rest[0] == '"') {
      char *endQ = strchr(rest + 1, '"');
      if (endQ && endQ > rest + 1) {
        *endQ = '\0';
        ssid = rest + 1;
        pass = trimInPlace(endQ + 1);
      }
    } else {
      char *sp = strchr(rest, ' ');
      if (sp) {
        *sp = '\0';
        ssid = rest;
        pass = trimInPlace(sp + 1);
      } else {
        ssid = rest;
      }
    }
    if (!ssid || !ssid[0]) {
      Serial.println("{\"ok\":false,\"err\":\"usage: wifi <ssid> <password>\"}");
      return;
    }
    bool ok = iohc_store::saveWifi(ssid, pass);
    char escSsid[80];
    iohc_codec::jsonEscapeBuf(ssid, escSsid, sizeof(escSsid));
    Serial.printf("{\"ok\":%s,\"cmd\":\"wifi\",\"ssid\":\"%s\"}\n", ok ? "true" : "false", escSsid);
    heltec_ui::markDirty(true, false);
    if (ok && !inSetupMode) {
      delay(250);
      ESP.restart();
    }
    return;
  }
  if (strcmp(line, "wifi_clear") == 0) {
    bool ok = iohc_store::clearWifi();
    Serial.printf("{\"ok\":%s,\"cmd\":\"wifi_clear\"}\n", ok ? "true" : "false");
    heltec_ui::markDirty(true, false);
    return;
  }
  Serial.println("{\"ok\":false,\"help\":\"status | setup | matter | wifi <ssid> <pass> | set_key <32hex> [6hex] | gen_key | extract | scan | pair | devs | add_dev | del_dev | poll | ota_url <url|clear> | auto_ota <on|off> | ota_update | ota_force | ota_query | decommission | reboot\"}");
}

static char serialBuf[196];
static size_t serialLen = 0;

static void pumpSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (serialLen > 0) {
        serialBuf[serialLen] = '\0';
        handleSerialLine(serialBuf);
        serialLen = 0;
      }
    } else if (serialLen + 1 < sizeof(serialBuf)) {
      serialBuf[serialLen++] = c;
    }
  }
}

static void ensureRfTask() {
  if (rfTaskStarted) return;
  uint32_t now = millis();
  if (lastRfStartAttemptMs && now - lastRfStartAttemptMs < 5000UL) return;
  lastRfStartAttemptMs = now;
  rfTaskStarted = iohc_rf::startTask();
  if (!rfTaskStarted) Serial.println("{\"evt\":\"error\",\"err\":\"rf_task_create_failed\"}");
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
    inOtaMode = true;
    boardPreRadioInit();
    heltec_ui::begin();
    heltec_ui::drawOtaProgress("HTTP/HTTPS OTA", "Connecting to Wi-Fi...", 0);
    startWifiSta();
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
  if (!iohc_rf::begin()) {
    Serial.println("{\"evt\":\"fatal\",\"err\":\"sx1262_init_failed\"}");
  }

  // 3. Determine whether to boot into Captive Portal Setup Mode or Production Matter Bridge Mode
  bool forcedSetup = iohc_store::consumeForceSetup();
  bool needsOnboarding = !wifiHasCredentials() || !iohc_rf::hasKey() || (iohc_rf::getBlindCount() == 0);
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
    matterBootDone = Matter.isStackStarted();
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
      matterBootDone = Matter.isStackStarted();
      matterStartedMs = millis();
      heltec_ui::markDirty(true, true);
      printStatus();
    } else if (connectedNow != lastWifiConnState) {
      lastWifiConnState = connectedNow;
      heltec_ui::markDirty(true, false);
      printStatus();
    }
  }

  if (matterBootDone && (bleRamReclaimed || (millis() - matterStartedMs) > 6000UL)) {
    ensureRfTask();
    if (!heltec_ui::isReady()) {
      heltec_ui::begin();
      heltec_ui::markDirty(true, true);
    }
  }

  if (decommissionPending) {
    decommissionPending = false;
    if (Matter.isStackStarted()) {
      Matter.decommission();
      refreshMatterOnboardingCache();
    }
    matterStateEvent = true;
  }

  static uint32_t lastInitialPollAttemptMs = 0;
  if (initialPollPending && rfTaskStarted && iohc_rf::hasKey() && iohc_rf::getBlindCount() > 0 &&
      (millis() - matterStartedMs) > 2500UL && millis() - lastInitialPollAttemptMs >= 1000UL) {
    lastInitialPollAttemptMs = millis();
    initialPollPending = !iohc_rf::enqueueSceneAll("poll");
  }

  uint8_t bCount = iohc_rf::getBlindCount();
  for (uint8_t i = 0; i < bCount; i++) {
    if (matterSyncNeeded[i].exchange(false)) {
      pushBlindStateToMatter(i);
    }
  }

  if (matterStateEvent) {
    matterStateEvent = false;
    refreshMatterOnboardingCache();
    printStatus();
    heltec_ui::markDirty(true, true);
  }

  heltec_ui::loop();
  serviceNightlyOta();
  delay(2);
}
