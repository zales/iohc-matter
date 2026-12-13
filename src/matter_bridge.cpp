#include "matter_bridge.h"
#include "firmware_version.h"
#include "reachability.h"
#include <Arduino.h>
#include <atomic>
#include <Matter.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"
#include "heltec_matter_ui.h"
#include "matter_ota.h"
#include "http_ota.h"

// Up to 16 dynamic Matter WindowCovering endpoints (only blindCount endpoints are initialized).
static MatterWindowCovering matterBlinds[iohc_rf::MAX_BLINDS];
static const MatterWindowCovering::PositionCalibration CALIB_PCT = {.open = 0, .closed = 100};

static std::atomic_bool matterSyncNeeded[iohc_rf::MAX_BLINDS]{};
static Reachability reachability[iohc_rf::MAX_BLINDS];
static std::atomic_bool matterStateEvent{false};
static thread_local bool syncingFromRf = false;
static bool skipStopLift[iohc_rf::MAX_BLINDS] = {};
static std::atomic_bool decommissionPending{false};
static std::atomic<uint8_t> cachedFabricCount{0};
static std::atomic_bool bleRamReclaimed{false};

// Cached Matter onboarding codes (populated once after Matter.begin() -> zero heap in loop/UI)
static char cachedManualCode[24] = "";
static char cachedQrPayload[64] = "";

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

void matterRequestDecommission() { decommissionPending = true; }

// Called from iohc_rf FreeRTOS task when a blind reports new physical state over 868 MHz.
void handleBlindRfStatus(uint8_t idx) {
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
                idx, b.name, static_cast<unsigned>(b.state), b.pos, b.targetPos, b.tilt, b.rssi);

  syncingFromRf = true;

  reachability[idx].sync(b.seen, millis(), [idx](bool seen) {
    namespace Info = chip::app::Clusters::BridgedDeviceBasicInformation;
    auto reachable = esp_matter_bool(seen);
    bool ok = matterBlinds[idx].updateAttributeVal(Info::Id, Info::Attributes::Reachable::Id, &reachable);
    if (!ok) Serial.printf("[MATTER] Reachable update failed idx=%u\n", idx);
    return ok;
  });

  if (b.pos >= 0) {
    uint16_t lift100ths = (uint16_t)((100 - b.pos) * 100);
    // Sync Arduino-ESP32's C++ cache with the real non-volatile Matter attribute first
    (void)matterBlinds[idx].getCurrentLiftPercent100ths();
    matterBlinds[idx].setCurrentLiftPercent100ths(lift100ths);
    if (b.state != iohc_rf::MotorState::Moving) {
      matterBlinds[idx].setTargetLiftPercent100ths(lift100ths);
    } else if (b.targetPos >= 0) {
      matterBlinds[idx].setTargetLiftPercent100ths((uint16_t)((100 - b.targetPos) * 100));
    }
  }
  if (hasTilt && b.tilt >= 0) {
    uint16_t tilt100ths = (uint16_t)((100 - b.tilt) * 100);
    (void)matterBlinds[idx].getCurrentTiltPercent100ths();
    matterBlinds[idx].setCurrentTiltPercent100ths(tilt100ths);
    if (b.state != iohc_rf::MotorState::Moving) {
      matterBlinds[idx].setTargetTiltPercent100ths(tilt100ths);
    }
  }

  if (b.state == iohc_rf::MotorState::Moving) {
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
    case iohc_store::CoverKind::HORIZONTAL_AWNING: return MatterWindowCovering::AWNING;
    case iohc_store::CoverKind::CURTAIN_TRACK: return MatterWindowCovering::DRAPERY;
    case iohc_store::CoverKind::VENETIAN_TILT:
    default:                                    return MatterWindowCovering::BLIND_LIFT_AND_TILT;
  }
}

void startMatterStack() {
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
      bnCfg.bridged_device_basic_information.reachable = false;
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
    if (snap[i].seen) {
      matterSyncNeeded[i] = true;
    }
  }
}

bool matterBleReleased() { return bleRamReclaimed.load(); }

bool serviceMatter() {
  if (decommissionPending.exchange(false)) {
    if (Matter.isStackStarted()) {
      Matter.decommission();
      refreshMatterOnboardingCache();
    }
    matterStateEvent = true;
  }

  uint8_t bCount = iohc_rf::getBlindCount();
  uint32_t now = millis();
  for (uint8_t i = 0; i < bCount; i++) {
    if (matterSyncNeeded[i].exchange(false) || reachability[i].retryDue(now)) {
      pushBlindStateToMatter(i);
    }
  }

  if (matterStateEvent.exchange(false)) {
    refreshMatterOnboardingCache();
    heltec_ui::markDirty(true, true);
    return true;
  }
  return false;
}
