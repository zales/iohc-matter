#include "iohc_rf.h"
#include "iohc_jobs.h"
#include "pairing_candidates.h"
#include <Arduino.h>
#include "radio_driver.h"
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_crypto.h"
#include <atomic>

namespace iohc_rf {

// ============================================================================
// Private state & synchronization primitives
// ============================================================================
static BlindInfo blinds[MAX_BLINDS];
static uint8_t blindCount = 0;

static DiscoveredDevice sniffedDevs[MAX_SNIFFED];
static uint8_t sniffedCount = 0;

static StatusCallback onBlindStatus = nullptr;
static KeyExtractedCallback onKeyExtracted = nullptr;

static JobQueue jobQueue;
static portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t mutexStorage;
static SemaphoreHandle_t radioMutex = xSemaphoreCreateMutexStatic(&mutexStorage);
static TaskHandle_t rfTaskHandle = nullptr;
static std::atomic_bool workerRunning{false};

static constexpr size_t PREAMBLE_RESP_BITS = 136;
static constexpr size_t PREAMBLE_COLD_BITS = 400;
static BackgroundPoller background;
static PairingCandidates candidates;

// Key extraction state machine
enum class ExtractState : uint8_t {
  DISARMED = 0,
  ARMED_IDLE = 1,
  SENT_DISCOVER_RESP = 2,
  SENT_CONFIRM_ACK = 3,
  SENT_CHALLENGE = 4,
  EXTRACTED = 5,
  SENT_NODE_VERIFY_RESP = 6,
};

struct ExtractContext {
  ExtractState state = ExtractState::DISARMED;
  uint8_t throwawayId[3] = {0};
  uint8_t challenge[6] = {0};
  uint8_t hubId[3] = {0};
  uint8_t recoveredKey[16] = {0};
  bool discoverPending = false;
  uint32_t discoverDueMs = 0;
  int discoverChan = 1;
  iohc::Frame discoverFrame{};
  uint32_t deadlineMs = 0;
};

static ExtractContext extCtx;
static std::atomic<ExtractState> reportedState{ExtractState::DISARMED};

// Only read the live source address while holding the radio mutex.
static const uint8_t *getSrcAddr() { return iohc_store::srcAddr; }

static inline void feedWdtSafe() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

struct RadioGuard {
  bool locked = false;
  explicit RadioGuard(TickType_t waitTicks = portMAX_DELAY) {
    if (radioMutex) locked = (xSemaphoreTake(radioMutex, waitTicks) == pdTRUE);
  }
  ~RadioGuard() {
    if (locked && radioMutex) xSemaphoreGive(radioMutex);
  }
};

static int findBlindLocked(const uint8_t dst[3]) {
  for (uint8_t i = 0; i < blindCount; i++) {
    if (memcmp(blinds[i].dst, dst, 3) == 0) return i;
  }
  return -1;
}

static void recordSniffed(const uint8_t src[3], float rssi, bool hasTilt) {
  portENTER_CRITICAL(&stateMux);
  if (findBlindLocked(src) >= 0) {
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  for (uint8_t i = 0; i < sniffedCount; i++) {
    if (memcmp(sniffedDevs[i].dst, src, 3) == 0) {
      sniffedDevs[i].rssi = rssi;
      if (hasTilt) sniffedDevs[i].hasTilt = true;
      portEXIT_CRITICAL(&stateMux);
      return;
    }
  }
  if (sniffedCount < MAX_SNIFFED) {
    DiscoveredDevice &d = sniffedDevs[sniffedCount++];
    memcpy(d.dst, src, 3);
    d.devType = 0;  // No type metadata in a passive position report.
    d.subType = 0;
    d.mfr = 0;
    d.rssi = rssi;
    d.hasTilt = hasTilt;
    d.fromPassive = true;
  }
  portEXIT_CRITICAL(&stateMux);
}

static bool applyStatusFrame(const uint8_t src[3], uint8_t cmd, const uint8_t *d, uint8_t dlen,
                             float rssi, bool *hasTilt = nullptr) {
  iohc_codec::ParsedStatus ps{};
  if (!iohc_codec::parseStatusPayload(cmd, d, dlen, ps)) return false;
  if (hasTilt && ps.tilt >= 0) *hasTilt = true;

  int idx = -1;
  portENTER_CRITICAL(&stateMux);
  idx = findBlindLocked(src);
  if (idx >= 0) {
    acceptStatus(blinds[idx], ps, rssi, millis(), cmd == 0x71);
  }
  portEXIT_CRITICAL(&stateMux);

  if (idx < 0) {
    recordSniffed(src, rssi, ps.tilt >= 0);
    return true;
  }
  if (onBlindStatus) onBlindStatus((uint8_t)idx);
  return true;
}

static bool execute2WByDstLocked(const uint8_t dst[3], JobType action, uint8_t value = 0) {
  if (!hasKey()) return false;
  const int idx = findBlindLocked(dst);
  const bool lowPower = idx >= 0 && blinds[idx].lowPower;
  const uint8_t kind = idx >= 0 ? blinds[idx].kind : (uint8_t)iohc_store::CoverKind::ROLLER_LIFT;

  iohc::Frame cmd{};
  cmd.ctrl0 = 0x40;
  cmd.ctrl1 = lowPower ? phy::LOW_POWER : 0;
  memcpy(cmd.dst, dst, 3);
  memcpy(cmd.src, getSrcAddr(), 3);
  cmd.cmd = 0x00;
  cmd.data[0] = 0x01;
  cmd.data[1] = 0xE7;
  cmd.dataLen = 6;
  if (action == JobType::STOP) {
    cmd.data[2] = 0xD2;
  } else if (action == JobType::SET_TILT) {
    const uint16_t tilt = iohc_codec::openPctToWire(value);
    cmd.data[2] = 0xD4;
    cmd.data[4] = 0x20;
    cmd.data[5] = tilt >> 8;
    cmd.data[6] = tilt & 0xFF;
    cmd.dataLen = 8;
  } else {
    if (action == JobType::OPEN) value = 100;
    if (action == JobType::CLOSE) value = 0;
    const uint16_t lift = iohc_codec::openPctToWire(liftPercent(kind, value));
    cmd.data[2] = lift >> 8;
    cmd.data[3] = lift & 0xFF;
  }

  uint8_t transcript[25];
  transcript[0] = cmd.cmd;
  memcpy(transcript + 1, cmd.data, cmd.dataLen);

  static const int TRY_CH[3] = {1, 0, 2};
  for (int attempt = 0; attempt < 3; attempt++) {
    feedWdtSafe();
    int ch = TRY_CH[attempt];
    if (!phy::transmitFrame(cmd, ch, phy::startBits(lowPower))) continue;

    iohc::Frame chFrame{};
    float rssiCh = 0;
    if (!phy::waitForFrame(dst, 0x3C, 350, chFrame, rssiCh) || chFrame.dataLen < 6) {
      vTaskDelay(pdMS_TO_TICKS(80));
      continue;
    }

    iohc::Frame auth{};
    auth.ctrl0 = 0x00;
    auth.ctrl1 = 0x00;
    memcpy(auth.dst, dst, 3);
    memcpy(auth.src, getSrcAddr(), 3);
    auth.cmd = 0x3D;
    if (!iohc::create2WHmac(transcript, 1 + cmd.dataLen, chFrame.data, iohc_store::systemKey, auth.data)) return false;
    auth.dataLen = 6;
    if (!phy::transmitFrame(auth, ch, PREAMBLE_RESP_BITS)) return false;

    iohc::Frame ans{};
    float rssiAns = 0;
    bool ack = phy::waitForFrame(dst, 0xFF, 400, ans, rssiAns);
    if (!phy::healthy() || (ack && (ans.cmd != 0x04 || ans.dataLen < 2))) return false;
    if (idx >= 0) {
      portENTER_CRITICAL(&stateMux);
      recordCommand(blinds[idx], action, value, ack ? ans.data : nullptr, ans.dataLen, millis());
      portEXIT_CRITICAL(&stateMux);
      if (ack && onBlindStatus) onBlindStatus((uint8_t)idx);
    }
    return true;  // Some motors accept the command without a final status.
  }
  return false;
}

static bool pollByDstLocked(const uint8_t dst[3], bool lowPower, bool *hasTiltOut = nullptr) {
  iohc::Frame req{};
  req.ctrl0 = 0x40;
  req.ctrl1 = lowPower ? phy::LOW_POWER : 0;
  memcpy(req.dst, dst, 3);
  memcpy(req.src, getSrcAddr(), 3);
  req.cmd = 0x03;
  req.data[0] = 0x03;
  req.data[1] = 0x20;
  req.data[2] = 0x01;
  req.data[3] = 0x00;
  req.dataLen = 4;

  static const int TRY_CH[3] = {1, 0, 2};
  for (int attempt = 0; attempt < 3; attempt++) {
    feedWdtSafe();
    int ch = TRY_CH[attempt];
    if (!phy::transmitFrame(req, ch, phy::startBits(lowPower))) continue;
    iohc::Frame ans{};
    float rssi = 0;
    if (phy::waitForFrame(dst, 0xFF, 400, ans, rssi)) {
      if (ans.cmd == 0x3C && ans.dataLen >= 6 && hasKey()) {
        uint8_t tr[5] = {req.cmd, req.data[0], req.data[1], req.data[2], req.data[3]};
        iohc::Frame auth{};
        auth.ctrl0 = 0x00;
        memcpy(auth.dst, dst, 3);
        memcpy(auth.src, getSrcAddr(), 3);
        auth.cmd = 0x3D;
        if (!iohc::create2WHmac(tr, 5, ans.data, iohc_store::systemKey, auth.data)) return false;
        auth.dataLen = 6;
        if (!phy::transmitFrame(auth, ch, PREAMBLE_RESP_BITS)) return false;
        if (!phy::waitForFrame(dst, 0xFF, 400, ans, rssi)) continue;
      }
      if (ans.cmd == 0x04 && ans.dataLen >= 6) {
        return applyStatusFrame(dst, ans.cmd, ans.data, ans.dataLen, rssi, hasTiltOut);
      }
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(60));
  }
  return false;
}

static bool getBlindDst(uint8_t idx, uint8_t dstOut[3]) {
  portENTER_CRITICAL(&stateMux);
  if (idx >= blindCount) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  memcpy(dstOut, blinds[idx].dst, 3);
  portEXIT_CRITICAL(&stateMux);
  return true;
}

static bool pollBlindLocked(uint8_t idx) {
  uint8_t dst[3];
  portENTER_CRITICAL(&stateMux);
  if (idx >= blindCount) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  memcpy(dst, blinds[idx].dst, 3);
  blinds[idx].lastPollMs = millis();
  portEXIT_CRITICAL(&stateMux);
  if (pollByDstLocked(dst, blinds[idx].lowPower)) return true;
  portENTER_CRITICAL(&stateMux);
  bool lost = failedPoll(blinds[idx], millis());
  portEXIT_CRITICAL(&stateMux);
  if (lost && onBlindStatus) onBlindStatus(idx);
  return false;
}

static void handleExtractionFrameLocked(const iohc::Frame &f, int rxCh) {
  if (extCtx.state == ExtractState::DISARMED) return;

  if (f.cmd == 0x28) {
    if (extCtx.state == ExtractState::ARMED_IDLE || extCtx.state == ExtractState::SENT_DISCOVER_RESP) {
      extCtx.state = ExtractState::SENT_DISCOVER_RESP;
      iohc::Frame resp{};
      resp.ctrl0 = 0xC0;
      resp.ctrl1 = 0x00;
      memcpy(resp.dst, f.src, 3);
      memcpy(resp.src, extCtx.throwawayId, 3);
      resp.cmd = 0x29;
      resp.data[0] = 0x00;
      resp.data[1] = 0x80;
      memcpy(resp.data + 2, extCtx.throwawayId, 3);
      resp.data[5] = 0x02;
      resp.data[6] = 0xDD;
      resp.data[7] = 0x00;
      resp.data[8] = 0x0E;
      resp.dataLen = 9;
      uint32_t slot = 1 + (esp_random() % 8);
      int step = 1 + (int)(esp_random() % 2);
      extCtx.discoverChan = (rxCh + step) % 3;
      extCtx.discoverFrame = resp;
      extCtx.discoverDueMs = millis() + slot * 41;
      extCtx.discoverPending = true;
      char hubHex[8];
      iohc_codec::toHexBuf(f.src, 3, hubHex, sizeof(hubHex));
      Serial.printf("{\"evt\":\"extract_step\",\"step\":\"0x28_rx\",\"hub\":\"%s\"}\n", hubHex);
    }
    return;
  }

  if (memcmp(f.dst, extCtx.throwawayId, 3) != 0) return;

  if (f.cmd == 0x2C) {
    extCtx.state = ExtractState::SENT_CONFIRM_ACK;
    extCtx.discoverPending = false;
    iohc::Frame ack{};
    ack.ctrl0 = 0x80;
    memcpy(ack.dst, f.src, 3);
    memcpy(ack.src, extCtx.throwawayId, 3);
    ack.cmd = 0x2D;
    if (!phy::transmitFrame(ack, rxCh, PREAMBLE_RESP_BITS)) return;
    phy::holdChannel(5000);
  } else if (f.cmd == 0x31) {
    if (extCtx.state != ExtractState::SENT_CHALLENGE) {
      esp_fill_random(extCtx.challenge, 6);
      memcpy(extCtx.hubId, f.src, 3);
      extCtx.state = ExtractState::SENT_CHALLENGE;
    }
    iohc::Frame chF{};
    chF.ctrl0 = 0x00;
    memcpy(chF.dst, f.src, 3);
    memcpy(chF.src, extCtx.throwawayId, 3);
    chF.cmd = 0x3C;
    memcpy(chF.data, extCtx.challenge, 6);
    chF.dataLen = 6;
    if (!phy::transmitFrame(chF, rxCh, PREAMBLE_RESP_BITS)) return;
    phy::holdChannel(5000);
  } else if (f.cmd == 0x32 && extCtx.state == ExtractState::SENT_CHALLENGE && f.dataLen >= 16) {
    const uint8_t kiCmd = 0x31;
    if (iohc::cryptKey2W(&kiCmd, 1, extCtx.challenge, f.data, extCtx.recoveredKey)) {
      extCtx.state = ExtractState::EXTRACTED;
      extCtx.deadlineMs = millis() + 60000;
      iohc::Frame cfm{};
      cfm.ctrl0 = 0x80;
      memcpy(cfm.dst, f.src, 3);
      memcpy(cfm.src, extCtx.throwawayId, 3);
      cfm.cmd = 0x33;
      if (!phy::transmitFrame(cfm, rxCh, PREAMBLE_RESP_BITS)) {
        extCtx.state = ExtractState::DISARMED;
        return;
      }

      if (!iohc_store::saveKeyAndSrc(extCtx.recoveredKey, extCtx.hubId)) {
        extCtx.state = ExtractState::DISARMED;
        Serial.println("{\"ok\":false,\"err\":\"nvs_write_failed\"}");
        return;
      }
      char hubHex[8];
      iohc_codec::toHexBuf(extCtx.hubId, 3, hubHex, sizeof(hubHex));
      Serial.printf("{\"evt\":\"key_extracted\",\"hub\":\"%s\"}\n", hubHex);
      if (onKeyExtracted) onKeyExtracted();
    }
  } else if (f.cmd == 0x36 && (extCtx.state == ExtractState::EXTRACTED ||
                               extCtx.state == ExtractState::SENT_NODE_VERIFY_RESP)) {
    extCtx.state = ExtractState::SENT_NODE_VERIFY_RESP;
    extCtx.deadlineMs = millis() + 60000;
    iohc::Frame r{};
    r.ctrl0 = 0x00;
    memcpy(r.dst, f.src, 3);
    memcpy(r.src, extCtx.throwawayId, 3);
    r.cmd = 0x37;
    memcpy(r.data, extCtx.throwawayId, 3);
    r.dataLen = 3;
    if (!phy::transmitFrame(r, rxCh, PREAMBLE_RESP_BITS)) extCtx.state = ExtractState::DISARMED;
  } else if (f.cmd == 0x3C && extCtx.state == ExtractState::SENT_NODE_VERIFY_RESP && f.dataLen >= 6) {
    uint8_t tr[4] = {0x37, extCtx.throwawayId[0], extCtx.throwawayId[1], extCtx.throwawayId[2]};
    iohc::Frame r{};
    r.ctrl0 = 0x80;
    memcpy(r.dst, f.src, 3);
    memcpy(r.src, extCtx.throwawayId, 3);
    r.cmd = 0x3D;
    if (!iohc::create2WHmac(tr, 4, f.data, extCtx.recoveredKey, r.data)) {
      extCtx.state = ExtractState::DISARMED;
      return;
    }
    r.dataLen = 6;
    if (!phy::transmitFrame(r, rxCh, PREAMBLE_RESP_BITS)) extCtx.state = ExtractState::DISARMED;
  }
}

static bool processJobsAndRxLocked() {
  uint32_t now = millis();

  // 0. Key extraction delayed 0x29 reply & auto-disarm timeout
  if (extCtx.state != ExtractState::DISARMED) {
    if (extCtx.discoverPending && (int32_t)(now - extCtx.discoverDueMs) >= 0) {
      extCtx.discoverPending = false;
      if (!phy::transmitFrame(extCtx.discoverFrame, extCtx.discoverChan, PREAMBLE_COLD_BITS)) {
        extCtx.state = ExtractState::DISARMED;
        return false;
      }
    }
    if ((int32_t)(now - extCtx.deadlineMs) >= 0) {
      extCtx.state = ExtractState::DISARMED;
      extCtx.discoverPending = false;
    }
  }

  // 1. Drain any queued RF jobs from Matter callbacks / UI / Serial
  RfJob job{};
  uint32_t expired = 0;
  portENTER_CRITICAL(&stateMux);
  for (uint8_t i = 0; i < blindCount; ++i) {
    if (expireMotion(blinds[i], now)) expired |= 1UL << i;
  }
  bool haveJob = jobQueue.pop(job);
  portEXIT_CRITICAL(&stateMux);
  while (expired && onBlindStatus) {
    onBlindStatus((uint8_t)__builtin_ctz(expired));
    expired &= expired - 1;
  }
  if (haveJob) {
    uint8_t dst[3];
    bool ok = job.type == JobType::POLL ? pollBlindLocked(job.blindIdx)
              : getBlindDst(job.blindIdx, dst) && execute2WByDstLocked(dst, job.type, job.value);
    Serial.printf("[RF JOB] idx=%u type=%u val=%u -> ok=%d\n",
                  job.blindIdx, (unsigned)job.type, job.value, ok ? 1 : 0);
    return true;
  }

  // 2. Scheduled post-movement follow-up polls
  portENTER_CRITICAL(&stateMux);
  int dueIdx = takeDuePoll(blinds, blindCount, now);
  if (dueIdx < 0 && extCtx.state == ExtractState::DISARMED && hasKey()) {
    dueIdx = background.next(blinds, blindCount, now);
  }
  portEXIT_CRITICAL(&stateMux);
  if (dueIdx >= 0) {
    bool ok = pollBlindLocked((uint8_t)dueIdx);
    Serial.printf("[RF POLL] idx=%d -> ok=%d\n", dueIdx, ok ? 1 : 0);
    return true;
  }

  // An unsolicited 0x04 may be another controller's EXECUTE receipt, not a status poll.
  if (phy::pending()) {
    int rxCh = phy::channel();
    iohc::Frame f{};
    float rssi = 0;
    if (phy::captureFastPacket(rssi, f)) {
      phy::holdChannel();
      if (extCtx.state != ExtractState::DISARMED) {
        handleExtractionFrameLocked(f, rxCh);
      }
      if (f.isTwoWay() && f.cmd == 0x71) {
        applyStatusFrame(f.src, f.cmd, f.data, f.dataLen, rssi);
      }
    }
    return true;
  }

  // 4. 3-channel auto-hop while idle
  phy::hopIfIdle();
  return false;
}

static void rfTaskEntry(void *arg) {
  (void)arg;
  esp_task_wdt_add(nullptr);
  bool recovering = false;
  uint32_t failedAt = 0;
  for (;;) {
    esp_task_wdt_reset();
    if (recovering && millis() - failedAt < 5000UL) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    bool busy = false;
    {
      RadioGuard guard(pdMS_TO_TICKS(50));
      if (guard.locked && !phy::healthy()) {
        if (!recovering) {
          extCtx.state = ExtractState::DISARMED;
          reportedState = extCtx.state;
          portENTER_CRITICAL(&stateMux);
          jobQueue.discardPendingMoves();
          for (uint8_t i = 0; i < blindCount; ++i) markOffline(blinds[i]);
          portEXIT_CRITICAL(&stateMux);
          if (onBlindStatus) {
            for (uint8_t i = 0; i < blindCount; ++i) onBlindStatus(i);
          }
          recovering = true;
        } else if (phy::initialize()) {
          recovering = false;
          if (blindCount && hasKey()) enqueueSceneAll("poll");
        } else {
          Serial.println("[RF] Radio recovery failed; retrying in 5 s");
        }
        failedAt = millis();
      } else if (guard.locked) {
        busy = processJobsAndRxLocked();
        if (reportedState.load() != extCtx.state) reportedState = extCtx.state;
      }
    }
    // Yield 1 ms when idle so loop(), PRG button, E-Ink & IDLE task run with zero lag
    if (!busy) vTaskDelay(1);
    else taskYIELD();
  }
}

// ============================================================================
// Public API
// ============================================================================
void setStatusCallback(StatusCallback cb) { onBlindStatus = cb; }
void setKeyExtractedCallback(KeyExtractedCallback cb) { onKeyExtracted = cb; }

bool hasKey() { return iohc_store::hasKey(); }

bool generateRandomKeyAndSrc() {
  RadioGuard guard;
  if (!guard.locked) return false;
  candidates.clear();
  return iohc_store::generateRandomKeyAndSrc();
}

bool setKeyHex(const char *keyHex, const char *srcHex) {
  uint8_t k[16];
  if (!iohc_codec::parseHex(keyHex, k, 16)) return false;
  RadioGuard guard;
  if (!guard.locked) return false;
  candidates.clear();
  uint8_t a[3];
  if (!srcHex || !srcHex[0]) return iohc_store::saveKeyAndSrc(k, getSrcAddr());
  if (!iohc_codec::parseHex(srcHex, a, 3)) return false;
  return iohc_store::saveKeyAndSrc(k, a);
}

void reloadFromStore() {
  RadioGuard guard;
  if (!guard.locked && rfTaskHandle) {
    Serial.println("[RF] Cannot lock device list");
    return;
  }
  portENTER_CRITICAL(&stateMux);
  BlindInfo prev[MAX_BLINDS];
  uint8_t prevCount = blindCount;
  if (prevCount > 0) memcpy(prev, blinds, prevCount * sizeof(BlindInfo));

  // Setup mode compacts the list on deletion. Remap pending jobs before releasing the radio.
  for (int i = prevCount - 1; i >= 0; --i) {
    if (iohc_store::findDevice(prev[i].dst) < 0) jobQueue.removeBlind((uint8_t)i);
  }
  blindCount = iohc_store::deviceCount;
  if (blindCount > MAX_BLINDS) blindCount = MAX_BLINDS;

  for (uint8_t i = 0; i < blindCount; i++) {
    const auto &e = iohc_store::devices[i];
    memset(&blinds[i], 0, sizeof(BlindInfo));
    memcpy(blinds[i].dst, e.dst, 3);
    strncpy(blinds[i].name, e.shortName, sizeof(blinds[i].name) - 1);
    strncpy(blinds[i].label, e.label, sizeof(blinds[i].label) - 1);
    blinds[i].kind = (uint8_t)e.kind();
    blinds[i].lowPower = e.lowPower();
    blinds[i].pos = -1;
    blinds[i].tilt = -1;
    blinds[i].targetPos = -1;
    blinds[i].targetTilt = -1;
    blinds[i].state = MotorState::Offline;

    for (uint8_t j = 0; j < prevCount; j++) {
      if (memcmp(prev[j].dst, e.dst, 3) == 0) {
        blinds[i].pos = liftPercent(blinds[i].kind, liftPercent(prev[j].kind, prev[j].pos));
        blinds[i].tilt = prev[j].tilt;
        blinds[i].targetPos = liftPercent(blinds[i].kind, liftPercent(prev[j].kind, prev[j].targetPos));
        blinds[i].targetTilt = prev[j].targetTilt;
        blinds[i].state = prev[j].state;
        blinds[i].pollFailures = prev[j].pollFailures;
        blinds[i].battery = prev[j].battery;
        blinds[i].lastRemaining = prev[j].lastRemaining;
        blinds[i].rssi = prev[j].rssi;
        blinds[i].seen = prev[j].seen;
        blinds[i].lastSeenMs = prev[j].lastSeenMs;
        blinds[i].lastPollMs = prev[j].lastPollMs;
        blinds[i].nextPollMs = prev[j].nextPollMs;
        break;
      }
    }
  }
  portEXIT_CRITICAL(&stateMux);
}

bool enqueueJob(uint8_t blindIdx, JobType type, uint8_t value) {
  portENTER_CRITICAL(&stateMux);
  bool ok = isReady() && blindIdx < blindCount && jobQueue.push({blindIdx, type, value});
  portEXIT_CRITICAL(&stateMux);
  if (!ok) Serial.printf("[RF] Rejected job idx=%u type=%u\n", blindIdx, (unsigned)type);
  return ok;
}

bool enqueueSceneAll(const char *scene) {
  portENTER_CRITICAL(&stateMux);
  bool ok = isReady() && jobQueue.scene(scene, blinds, blindCount);
  portEXIT_CRITICAL(&stateMux);
  if (!ok) Serial.println("[RF] Scene rejected (radio unavailable, invalid scene, no blinds or queue full)");
  return ok;
}

bool saveDiscoveredDevices(const DiscoveredDevice *found, uint8_t count) {
  for (uint8_t i = 0; i < count; ++i) {
    const auto &d = found[i];
    int idx = iohc_store::findDevice(d.dst);
    if (idx < 0) {
      char label[32];
      snprintf(label, sizeof(label), "Blind %u", (unsigned)(iohc_store::deviceCount + 1));
      if (!iohc_store::upsertDevice(d.dst, label, discoveredKind(d), d.lowPower)) return false;
    }
  }
  return true;
}

uint8_t getBlindCount() {
  portENTER_CRITICAL(&stateMux);
  uint8_t c = blindCount;
  portEXIT_CRITICAL(&stateMux);
  return c;
}

bool getBlindSnapshot(uint8_t idx, BlindInfo &out) {
  portENTER_CRITICAL(&stateMux);
  if (idx >= blindCount) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  out = blinds[idx];
  portEXIT_CRITICAL(&stateMux);
  return true;
}

uint8_t getAllBlindsSnapshot(BlindInfo *out, uint8_t maxOut) {
  if (!out || maxOut == 0) return 0;
  portENTER_CRITICAL(&stateMux);
  uint8_t n = (blindCount < maxOut) ? blindCount : maxOut;
  if (n > 0) memcpy(out, blinds, n * sizeof(BlindInfo));
  portEXIT_CRITICAL(&stateMux);
  return n;
}

uint8_t getSniffedSnapshot(DiscoveredDevice *out, uint8_t maxOut) {
  if (!out || maxOut == 0) return 0;
  portENTER_CRITICAL(&stateMux);
  uint8_t n = (sniffedCount < maxOut) ? sniffedCount : maxOut;
  if (n > 0) memcpy(out, sniffedDevs, n * sizeof(DiscoveredDevice));
  portEXIT_CRITICAL(&stateMux);
  return n;
}

bool isReady() { return workerRunning.load() && phy::healthy(); }

bool begin() {
  if (rfTaskHandle || phy::healthy()) return phy::healthy();
  RadioGuard guard;
  if (!guard.locked) {
    Serial.println("[RF] Radio mutex unavailable");
    return false;
  }
  if (!iohc::cryptoSelfTest()) {
    Serial.println("{\"evt\":\"fatal\",\"err\":\"crypto_selftest_failed\"}");
    return false;
  }
  if (phy::initialize()) return true;
  Serial.println("{\"evt\":\"error\",\"err\":\"sx1262_init_failed\"}");
  return false;
}

bool startTask() {
  if (!phy::healthy()) return false;
  if (rfTaskHandle != nullptr) return true;
  BaseType_t rc = xTaskCreatePinnedToCore(rfTaskEntry, "iohc_rf", 4096, nullptr, 2, &rfTaskHandle, 1);
  workerRunning = rc == pdPASS;
  if (rc != pdPASS) Serial.println("{\"evt\":\"error\",\"err\":\"rf_task_create_failed\"}");
  return rc == pdPASS;
}

bool testCommandByDst(const uint8_t dst[3], const char *action) {
  if (!action) return false;
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  if (strcmp(action, "open") == 0) return execute2WByDstLocked(dst, JobType::OPEN);
  if (strcmp(action, "close") == 0) return execute2WByDstLocked(dst, JobType::CLOSE);
  if (strcmp(action, "stop") == 0) return execute2WByDstLocked(dst, JobType::STOP);
  if (strcmp(action, "poll") == 0) {
    int idx = findBlindLocked(dst);
    if (idx >= 0) return pollBlindLocked((uint8_t)idx);
    return pollByDstLocked(dst, false);
  }
  return false;
}

bool testPosByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  return execute2WByDstLocked(dst, JobType::SET_POS, constrain(openPct, 0, 100));
}

bool testTiltByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  return execute2WByDstLocked(dst, JobType::SET_TILT, constrain(openPct, 0, 100));
}

template <typename OnReply>
static bool listenLocked(int ch, uint32_t duration, bool hop, OnReply onReply) {
  uint32_t start = millis(), lastSwitch = micros();
  if (ch != phy::channel() && !phy::switchChannel(ch)) return false;
  while (millis() - start < duration) {
    if (!isReady()) return false;
    feedWdtSafe();
    if (phy::pending()) {
      float rssi = 0;
      iohc::Frame f{};
      if (phy::captureFastPacket(rssi, f) && f.isTwoWay() && onReply(f, rssi, ch)) return true;
    } else if (hop && micros() - lastSwitch >= phy::HOP_DWELL_US) {
      if (phy::preambleDetected()) {
        vTaskDelay(pdMS_TO_TICKS(15));
      } else {
        ch = (ch + 1) % 3;
        if (!phy::switchChannel(ch)) return false;
        lastSwitch = micros();
      }
    }
    taskYIELD();
  }
  return isReady();
}

template <typename OnDevice>
static PairResult discoverLocked(bool paired, OnDevice onDevice) {
  PairResult result = PairResult::NotFound;
  // Search normally first, then include duty-cycled receivers in one long wake-up pass.
  constexpr int channels[] = {1, 0, 2, 1};
  for (int pass = 0; pass < 4; ++pass) {
    const bool wake = pass == 3;
    const int ch = channels[pass];
    feedWdtSafe();
    iohc::Frame req{};
    req.ctrl0 = 0xC0;
    req.ctrl1 = wake ? (phy::LOW_POWER | (paired ? 0x10 : 0)) : 0;
    memcpy(req.dst, iohc::BROADCAST_DISCOVER, 3);
    memcpy(req.src, getSrcAddr(), 3);
    req.cmd = paired ? 0x2A : 0x28;
    if (paired) {
      esp_fill_random(req.data, 6);
      if (!iohc::create2WHmac(&req.cmd, 1, req.data, iohc_store::systemKey, req.data + 6))
        return PairResult::Failed;
      req.dataLen = 12;
    }
    if (!phy::transmitFrame(req, ch, phy::startBits(wake))) return PairResult::Unavailable;

    bool done = false;
    bool ok = listenLocked(wake ? ch : (ch + 1) % 3, 2000, true, [&](const iohc::Frame &f, float rssi, int rx) {
      if (f.cmd != req.cmd + 1 || memcmp(f.dst, req.src, 3) != 0) return false;
      if (!PairingCandidates::isReplyFor(f, req.src, req.cmd + 1)) {
        if (result == PairResult::NotFound) result = PairResult::InvalidReply;
        return false;
      }
      const auto d = discoveryInfo(f, rssi);
      if (!iohc_codec::isCoverDevType(d.devType)) {
        if (result != PairResult::Ok) result = PairResult::Unsupported;
        return false;
      }
      result = PairResult::Ok;
      done = onDevice(d, rx);
      return done;
    });
    if (!ok) return PairResult::Unavailable;
    if (done) break;
  }
  return result;
}

static PairResult checkDiscoveryLocked(bool adding) {
  return pairingReady(isReady(), hasKey(), extCtx.state != ExtractState::DISARMED,
                      adding ? iohc_store::deviceCount : 0);
}

PairResult scanPairedDevices(DiscoveredDevice *out, uint8_t maxOut, uint8_t &count) {
  count = 0;
  if (!out || maxOut == 0) return PairResult::Failed;
  RadioGuard guard;
  if (!guard.locked) return PairResult::Unavailable;
  auto ready = checkDiscoveryLocked(false);
  if (ready != PairResult::Ok) return ready;
  candidates.clear();
  auto result = discoverLocked(true, [&](const DiscoveredDevice &d, int) {
    for (uint8_t j = 0; j < count; j++)
      if (memcmp(out[j].dst, d.dst, 3) == 0) return false;
    out[count++] = d;
    char hex[8];
    iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
    Serial.printf("{\"evt\":\"scan_dev\",\"dst\":\"%s\",\"type\":%u,\"sub\":%u,\"mfr\":%u,\"rssi\":%.1f}\n",
                  hex, d.devType, d.subType, d.mfr, d.rssi);
    return count == maxOut;
  });
  if (result == PairResult::NotFound) return PairResult::Ok;
  if (result != PairResult::Ok) return result;
  for (uint8_t i = 0; i < count; i++) {
    feedWdtSafe();
    int idx = findBlindLocked(out[i].dst);
    // Existing profiles, including manual overrides, need no capability probe.
    if (idx >= 0) continue;
    if (!pollByDstLocked(out[i].dst, out[i].lowPower, &out[i].hasTilt))
      Serial.printf("[RF] No status for discovery result %u; using advertised type\n", i);
    if (!isReady()) return PairResult::Unavailable;
    taskYIELD();
  }
  return PairResult::Ok;
}

static PairResult enrollLocked(DiscoveredDevice &device, int foundCh) {
  const uint8_t *devId = device.dst;
  iohc::Frame cfm{};
  cfm.ctrl0 = 0x40;
  cfm.ctrl1 = device.lowPower ? phy::LOW_POWER : 0;
  memcpy(cfm.dst, devId, 3);
  memcpy(cfm.src, getSrcAddr(), 3);
  cfm.cmd = 0x2C;
  cfm.dataLen = 0;
  auto confirmation = confirmDiscovery([&](bool hop, uint32_t timeout) {
    if (!phy::transmitFrame(cfm, foundCh, phy::startBits(device.lowPower))) return PairResult::Unavailable;
    auto reply = PairResult::NotFound;
    bool ok = listenLocked(foundCh, timeout, hop, [&](const iohc::Frame &f, float, int) {
      if (memcmp(f.src, devId, 3) || memcmp(f.dst, cfm.src, 3)) return false;
      if (f.cmd == 0x2D) reply = PairResult::Ok;
      if (f.cmd == 0xFE) reply = PairResult::Refused;
      return reply != PairResult::NotFound;
    });
    return ok ? reply : PairResult::Unavailable;
  });
  // Some motors omit the discovery acknowledgement but still complete pairing.
  if (confirmation == PairResult::NotFound) Serial.println("[RF] Discovery acknowledgement missing after 3 attempts");
  else if (confirmation != PairResult::Ok) return confirmation;
  vTaskDelay(pdMS_TO_TICKS(300));

  bool keyOk = false;
  for (int attempt = 0; attempt < 3 && !keyOk; attempt++) {
    feedWdtSafe();
    int ch = (foundCh + attempt) % 3;
    iohc::Frame ki{};
    ki.ctrl0 = 0x40;
    ki.ctrl1 = cfm.ctrl1;
    memcpy(ki.dst, devId, 3);
    memcpy(ki.src, getSrcAddr(), 3);
    ki.cmd = 0x31;
    ki.dataLen = 0;
    if (!phy::transmitFrame(ki, ch, phy::startBits(device.lowPower))) return PairResult::Unavailable;

    iohc::Frame chF{};
    float r1 = 0;
    if (!phy::waitForFrame(devId, 0xFF, 450, chF, r1)) {
      if (!isReady()) return PairResult::Unavailable;
      vTaskDelay(pdMS_TO_TICKS(150));
      continue;
    }
    if (chF.cmd == 0xFE) return PairResult::Refused;
    if (chF.cmd != 0x3C || chF.dataLen != 6) return PairResult::InvalidReply;

    iohc::Frame kt{};
    kt.ctrl0 = 0x00;
    kt.ctrl1 = cfm.ctrl1;
    memcpy(kt.dst, devId, 3);
    memcpy(kt.src, getSrcAddr(), 3);
    kt.cmd = 0x32;
    const uint8_t kiCmd = 0x31;
    if (!iohc::cryptKey2W(&kiCmd, 1, chF.data, iohc_store::systemKey, kt.data)) return PairResult::Failed;
    kt.dataLen = 16;
    if (!phy::transmitFrame(kt, ch, PREAMBLE_RESP_BITS)) return PairResult::NotConfirmed;

    iohc::Frame nextF{};
    float r2 = 0;
    if (!phy::waitForFrame(devId, 0xFF, 500, nextF, r2)) return PairResult::NotConfirmed;
    if (nextF.cmd == 0x3C && nextF.dataLen == 6) {
      uint8_t tr[17];
      tr[0] = 0x32;
      memcpy(tr + 1, kt.data, 16);
      iohc::Frame auth{};
      auth.ctrl0 = 0x00;
      auth.ctrl1 = 0x00;
      memcpy(auth.dst, devId, 3);
      memcpy(auth.src, getSrcAddr(), 3);
      auth.cmd = 0x3D;
      if (!iohc::create2WHmac(tr, 17, nextF.data, iohc_store::systemKey, auth.data)) return PairResult::Failed;
      auth.dataLen = 6;
      if (!phy::transmitFrame(auth, ch, PREAMBLE_RESP_BITS) ||
          !phy::waitForFrame(devId, 0xFF, 500, nextF, r2)) return PairResult::NotConfirmed;
    }
    if (nextF.cmd == 0xFE) return PairResult::Refused;
    if (nextF.cmd != 0x33) return PairResult::NotConfirmed;
    keyOk = true;
    foundCh = ch;
  }

  if (!isReady()) return PairResult::Unavailable;
  if (!keyOk) return PairResult::NoHandshake;
  {
    vTaskDelay(pdMS_TO_TICKS(200));
    iohc::Frame cfg{};
    cfg.ctrl0 = 0x40;
    cfg.ctrl1 = cfm.ctrl1;
    memcpy(cfg.dst, devId, 3);
    memcpy(cfg.src, getSrcAddr(), 3);
    cfg.cmd = 0x6F;
    const uint8_t cfgData[5] = {0xE0, 0x10, 0x0A, 0x08, 0x00};
    memcpy(cfg.data, cfgData, 5);
    cfg.dataLen = 5;
    if (!phy::transmitFrame(cfg, foundCh, phy::startBits(device.lowPower))) return PairResult::Unverified;
    iohc::Frame ch6f{};
    float r6f = 0;
    if (phy::waitForFrame(devId, 0xFF, 400, ch6f, r6f) && ch6f.cmd == 0x3C && ch6f.dataLen >= 6) {
      uint8_t tr[6] = {0x6F, 0xE0, 0x10, 0x0A, 0x08, 0x00};
      iohc::Frame auth{};
      auth.ctrl0 = 0x00;
      auth.ctrl1 = 0x00;
      memcpy(auth.dst, devId, 3);
      memcpy(auth.src, getSrcAddr(), 3);
      auth.cmd = 0x3D;
      if (!iohc::create2WHmac(tr, 6, ch6f.data, iohc_store::systemKey, auth.data)) return PairResult::Unverified;
      auth.dataLen = 6;
      if (!phy::transmitFrame(auth, foundCh, PREAMBLE_RESP_BITS)) return PairResult::Unverified;
      device.configWarning = !phy::waitForFrame(devId, 0x70, 300, ch6f, r6f);
    } else {
      device.configWarning = true;
    }
  }
  return isReady() ? PairResult::Ok : PairResult::Unverified;
}

static PairResult pairLocked(DiscoveredDevice &outDev, const DiscoveredDevice *selected) {
  int channel = -1;
  auto result = discoverLocked(false, [&](const DiscoveredDevice &d, int ch) {
    if (iohc_store::findDevice(d.dst) >= 0 || (selected && !PairingCandidates::matches(*selected, d)))
      return false;
    outDev = d;
    if (selected) outDev.lowPower |= selected->lowPower;
    channel = ch;
    return true;
  });
  if (result != PairResult::Ok) return result;
  if (channel < 0) return PairResult::NotFound;
  result = enrollLocked(outDev, channel);
  if (result != PairResult::Ok) return result;
  return pollByDstLocked(outDev.dst, outDev.lowPower, &outDev.hasTilt)
             ? PairResult::Ok : PairResult::Unverified;
}

const char *pairResultCode(PairResult result) {
  switch (result) {
    case PairResult::Ok: return "ok";
    case PairResult::Unavailable: return "unavailable";
    case PairResult::NoKey: return "no_system_key";
    case PairResult::Busy: return "busy";
    case PairResult::Full: return "full";
    case PairResult::Stale: return "stale";
    case PairResult::NotFound: return "not_found";
    case PairResult::InvalidReply: return "invalid_reply";
    case PairResult::Unsupported: return "unsupported";
    case PairResult::NoHandshake: return "no_handshake";
    case PairResult::Refused: return "refused";
    case PairResult::NotConfirmed: return "not_confirmed";
    case PairResult::Unverified: return "unverified";
    case PairResult::SaveFailed: return "save_failed";
    case PairResult::Failed: return "pair_failed";
  }
  return "pair_failed";
}

PairResult pairNewDevice(DiscoveredDevice &outDev) {
  RadioGuard guard;
  if (!guard.locked) return PairResult::Unavailable;
  candidates.clear();
  auto ready = checkDiscoveryLocked(true);
  return ready == PairResult::Ok ? pairLocked(outDev, nullptr) : ready;
}

PairResult scanCandidates(DiscoveredDevice (&out)[MAX_BLINDS], uint8_t &count) {
  count = 0;
  RadioGuard guard;
  if (!guard.locked) return PairResult::Unavailable;
  candidates.clear();
  auto ready = checkDiscoveryLocked(true);
  if (ready != PairResult::Ok) return ready;
  auto result = discoverLocked(false, [](const DiscoveredDevice &d, int) {
    if (iohc_store::findDevice(d.dst) < 0) candidates.add(d);
    return false;
  });
  if (result != PairResult::Ok && result != PairResult::NotFound) {
    candidates.clear();
    return result;
  }
  count = candidates.finish(millis(), out);
  return PairResult::Ok;
}

PairResult pairCandidate(const uint8_t dst[3], DiscoveredDevice &outDev) {
  RadioGuard guard;
  if (!guard.locked) return PairResult::Unavailable;
  auto ready = checkDiscoveryLocked(true);
  if (ready != PairResult::Ok) return ready;
  DiscoveredDevice selected{};
  if (iohc_store::findDevice(dst) >= 0 || !candidates.take(dst, millis(), selected))
    return PairResult::Stale;
  return pairLocked(outDev, &selected);
}

bool armKeyExtract(uint32_t windowMs) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  candidates.clear();
  extCtx = ExtractContext{};
  esp_fill_random(extCtx.throwawayId, 3);
  extCtx.throwawayId[0] |= 0x20;
  extCtx.state = ExtractState::ARMED_IDLE;
  reportedState = extCtx.state;
  extCtx.deadlineMs = millis() + windowMs;
  char hex[8];
  iohc_codec::toHexBuf(extCtx.throwawayId, 3, hex, sizeof(hex));
  Serial.printf("{\"evt\":\"extract_armed\",\"id\":\"%s\"}\n", hex);
  return true;
}

void disarmKeyExtract() {
  RadioGuard guard;
  if (!guard.locked) return;
  extCtx.state = ExtractState::DISARMED;
  reportedState = extCtx.state;
  extCtx.discoverPending = false;
}

const char *getExtractStateStr() {
  switch (reportedState.load()) {
    case ExtractState::DISARMED:              return "idle";
    case ExtractState::ARMED_IDLE:            return "waiting";
    case ExtractState::SENT_DISCOVER_RESP:    return "discovered";
    case ExtractState::SENT_CONFIRM_ACK:      return "confirmed";
    case ExtractState::SENT_CHALLENGE:        return "challenge";
    case ExtractState::EXTRACTED:
    case ExtractState::SENT_NODE_VERIFY_RESP: return "extracted";
    default:                                  return "idle";
  }
}

}  // namespace iohc_rf
