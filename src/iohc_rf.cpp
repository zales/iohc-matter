#include "iohc_rf.h"
#include "iohc_jobs.h"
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
static constexpr size_t PREAMBLE_START_BITS = 400;
static constexpr size_t PREAMBLE_COLD_BITS = 400;
static BackgroundPoller background;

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
    d.devType = hasTilt ? 2 : 1;
    d.subType = 0;
    d.mfr = 0;
    d.rssi = rssi;
    d.hasTilt = hasTilt;
    d.fromPassive = true;
  }
  portEXIT_CRITICAL(&stateMux);
}

static bool applyStatusFrame(const uint8_t src[3], uint8_t cmd, const uint8_t *d, uint8_t dlen, float rssi) {
  iohc_codec::ParsedStatus ps{};
  if (!iohc_codec::parseStatusPayload(cmd, d, dlen, ps)) return false;

  int idx = -1;
  portENTER_CRITICAL(&stateMux);
  idx = findBlindLocked(src);
  if (idx >= 0) {
    acceptStatus(blinds[idx], ps, rssi, millis());
  }
  portEXIT_CRITICAL(&stateMux);

  if (idx < 0) {
    recordSniffed(src, rssi, ps.tilt >= 0);
    return true;
  }
  if (onBlindStatus) onBlindStatus((uint8_t)idx);
  return true;
}

static bool execute2WByDstLocked(const uint8_t dst[3], const uint8_t *payload, uint8_t payloadLen,
                                 bool *gotStatusOut = nullptr) {
  if (gotStatusOut) *gotStatusOut = false;
  if (!hasKey() || !payload || payloadLen == 0 || payloadLen > sizeof(iohc::Frame::data)) return false;

  iohc::Frame cmd{};
  cmd.ctrl0 = 0x40;
  cmd.ctrl1 = 0x00;
  memcpy(cmd.dst, dst, 3);
  memcpy(cmd.src, getSrcAddr(), 3);
  cmd.cmd = 0x00;
  memcpy(cmd.data, payload, payloadLen);
  cmd.dataLen = payloadLen;

  uint8_t transcript[25];
  transcript[0] = cmd.cmd;
  memcpy(transcript + 1, payload, payloadLen);

  static const int TRY_CH[3] = {1, 0, 2};
  for (int attempt = 0; attempt < 3; attempt++) {
    feedWdtSafe();
    int ch = TRY_CH[attempt];
    if (!phy::transmitFrame(cmd, ch, PREAMBLE_START_BITS)) continue;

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
    if (!iohc::create2WHmac(transcript, 1 + payloadLen, chFrame.data, iohc_store::systemKey, auth.data)) return false;
    auth.dataLen = 6;
    if (!phy::transmitFrame(auth, ch, PREAMBLE_RESP_BITS)) return false;

    iohc::Frame ans{};
    float rssiAns = 0;
    if (phy::waitForFrame(dst, 0xFF, 400, ans, rssiAns)) {
      if (ans.cmd == 0x04 && applyStatusFrame(dst, ans.cmd, ans.data, ans.dataLen, rssiAns)) {
        if (gotStatusOut) *gotStatusOut = true;
        return true;
      }
      return false;
    }
    return phy::healthy();  // Some motors accept the command without a final status.
  }
  return false;
}

static bool pollByDstLocked(const uint8_t dst[3], bool *hasTiltOut = nullptr) {
  iohc::Frame req{};
  req.ctrl0 = 0x40;
  req.ctrl1 = 0x00;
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
    if (!phy::transmitFrame(req, ch, PREAMBLE_START_BITS)) continue;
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
        if (hasTiltOut) {
          bool tiltPresent = (ans.dataLen >= 15 && ans.data[12] == 0x20 &&
                              iohc_codec::wireToOpenPct((uint16_t)(((uint16_t)ans.data[13] << 8) | ans.data[14])) >= 0);
          *hasTiltOut = tiltPresent;
        }
        return applyStatusFrame(dst, ans.cmd, ans.data, ans.dataLen, rssi);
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
  if (pollByDstLocked(dst)) return true;
  portENTER_CRITICAL(&stateMux);
  bool lost = failedPoll(blinds[idx], millis());
  portEXIT_CRITICAL(&stateMux);
  if (lost && onBlindStatus) onBlindStatus(idx);
  return false;
}

static bool sendOpenLocked(uint8_t idx) {
  uint8_t dst[3];
  if (!getBlindDst(idx, dst)) return false;
  const uint8_t p[6] = {0x01, 0xE7, 0x00, 0x00, 0x00, 0x00};
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 6, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    if (idx < blindCount) {
      blinds[idx].targetPos = 100;
      blinds[idx].nextPollMs = (millis() + 2500UL) | 1UL;
    }
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

static bool sendCloseLocked(uint8_t idx) {
  uint8_t dst[3];
  if (!getBlindDst(idx, dst)) return false;
  const uint8_t p[6] = {0x01, 0xE7, 0xC8, 0x00, 0x00, 0x00};
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 6, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    if (idx < blindCount) {
      blinds[idx].targetPos = 0;
      blinds[idx].nextPollMs = (millis() + 2500UL) | 1UL;
    }
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

static bool sendStopLocked(uint8_t idx) {
  uint8_t dst[3];
  if (!getBlindDst(idx, dst)) return false;
  const uint8_t p[6] = {0x01, 0xE7, 0xD2, 0x00, 0x00, 0x00};
  bool ok = execute2WByDstLocked(dst, p, 6);
  if (ok) {
    portENTER_CRITICAL(&stateMux);
    if (idx < blindCount) blinds[idx].nextPollMs = (millis() + 1200UL) | 1UL;
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

static bool sendPosLocked(uint8_t idx, int openPct) {
  uint8_t dst[3];
  if (!getBlindDst(idx, dst)) return false;
  int clamped = constrain(openPct, 0, 100);
  uint16_t pw = iohc_codec::openPctToWire(clamped);
  const uint8_t p[6] = {0x01, 0xE7, (uint8_t)(pw >> 8), (uint8_t)(pw & 0xFF), 0x00, 0x00};
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 6, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    if (idx < blindCount) {
      blinds[idx].targetPos = (int8_t)clamped;
      blinds[idx].nextPollMs = (millis() + 2500UL) | 1UL;
    }
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

static bool sendTiltLocked(uint8_t idx, int openPct) {
  uint8_t dst[3];
  if (!getBlindDst(idx, dst)) return false;
  int clamped = constrain(openPct, 0, 100);
  uint16_t tw = iohc_codec::openPctToWire(clamped);
  const uint8_t p[8] = {0x01, 0xE7, 0xD4, 0x00, 0x20, (uint8_t)(tw >> 8), (uint8_t)(tw & 0xFF), 0x00};
  portENTER_CRITICAL(&stateMux);
  if (idx < blindCount) blinds[idx].targetTilt = (int8_t)clamped;
  portEXIT_CRITICAL(&stateMux);
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 8, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    if (idx < blindCount) blinds[idx].nextPollMs = (millis() + 2000UL) | 1UL;
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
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
    bool ok = false;
    switch (job.type) {
      case JobType::OPEN:     ok = sendOpenLocked(job.blindIdx); break;
      case JobType::CLOSE:    ok = sendCloseLocked(job.blindIdx); break;
      case JobType::STOP:     ok = sendStopLocked(job.blindIdx); break;
      case JobType::SET_POS:  ok = sendPosLocked(job.blindIdx, job.value); break;
      case JobType::SET_TILT: ok = sendTiltLocked(job.blindIdx, job.value); break;
      case JobType::POLL:     ok = pollBlindLocked(job.blindIdx); break;
    }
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

  // 3. Unsolicited RF frames (key extraction responder + 0x71 / 0x04 status broadcasts)
  if (phy::pending()) {
    int rxCh = phy::channel();
    iohc::Frame f{};
    float rssi = 0;
    if (phy::captureFastPacket(rssi, f)) {
      phy::holdChannel();
      if (extCtx.state != ExtractState::DISARMED) {
        handleExtractionFrameLocked(f, rxCh);
      }
      if (f.cmd == 0x71 || f.cmd == 0x04) {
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
  return guard.locked && iohc_store::generateRandomKeyAndSrc();
}

bool setKeyHex(const char *keyHex, const char *srcHex) {
  uint8_t k[16];
  if (!iohc_codec::parseHex(keyHex, k, 16)) return false;
  RadioGuard guard;
  if (!guard.locked) return false;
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
    blinds[i].kind = e.kind;
    blinds[i].pos = -1;
    blinds[i].tilt = -1;
    blinds[i].targetPos = -1;
    blinds[i].targetTilt = -1;
    blinds[i].state = MotorState::Offline;

    for (uint8_t j = 0; j < prevCount; j++) {
      if (memcmp(prev[j].dst, e.dst, 3) == 0) {
        blinds[i].pos = prev[j].pos;
        blinds[i].tilt = prev[j].tilt;
        blinds[i].targetPos = prev[j].targetPos;
        blinds[i].targetTilt = prev[j].targetTilt;
        blinds[i].state = prev[j].state;
        blinds[i].pollFailures = prev[j].pollFailures;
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
  using iohc_store::CoverKind;
  for (uint8_t i = 0; i < count; ++i) {
    const auto &d = found[i];
    int idx = iohc_store::findDevice(d.dst);
    if (idx < 0) {
      char label[32];
      snprintf(label, sizeof(label), "Blind %u", (unsigned)(iohc_store::deviceCount + 1));
      if (!iohc_store::upsertDevice(d.dst, label, d.hasTilt ? CoverKind::VENETIAN_TILT : CoverKind::ROLLER_LIFT))
        return false;
    } else if (d.hasTilt && iohc_store::devices[idx].kind != (uint8_t)CoverKind::VENETIAN_TILT) {
      if (!iohc_store::upsertDevice(d.dst, nullptr, CoverKind::VENETIAN_TILT)) return false;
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
  if (strcmp(action, "open") == 0) {
    const uint8_t p[6] = {0x01, 0xE7, 0x00, 0x00, 0x00, 0x00};
    return execute2WByDstLocked(dst, p, 6);
  }
  if (strcmp(action, "close") == 0) {
    const uint8_t p[6] = {0x01, 0xE7, 0xC8, 0x00, 0x00, 0x00};
    return execute2WByDstLocked(dst, p, 6);
  }
  if (strcmp(action, "stop") == 0) {
    const uint8_t p[6] = {0x01, 0xE7, 0xD2, 0x00, 0x00, 0x00};
    return execute2WByDstLocked(dst, p, 6);
  }
  if (strcmp(action, "poll") == 0) {
    int idx = findBlindLocked(dst);
    if (idx >= 0) return pollBlindLocked((uint8_t)idx);
    return pollByDstLocked(dst);
  }
  return false;
}

bool testPosByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  int clamped = constrain(openPct, 0, 100);
  uint16_t pw = iohc_codec::openPctToWire(clamped);
  const uint8_t p[6] = {0x01, 0xE7, (uint8_t)(pw >> 8), (uint8_t)(pw & 0xFF), 0x00, 0x00};
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 6, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    int idx = findBlindLocked(dst);
    if (idx >= 0) {
      blinds[idx].targetPos = (int8_t)clamped;
      blinds[idx].nextPollMs = (millis() + 2500UL) | 1UL;
    }
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

bool testTiltByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
  int clamped = constrain(openPct, 0, 100);
  uint16_t tw = iohc_codec::openPctToWire(clamped);
  const uint8_t p[8] = {0x01, 0xE7, 0xD4, 0x00, 0x20, (uint8_t)(tw >> 8), (uint8_t)(tw & 0xFF), 0x00};
  portENTER_CRITICAL(&stateMux);
  int idx = findBlindLocked(dst);
  if (idx >= 0) blinds[idx].targetTilt = (int8_t)clamped;
  portEXIT_CRITICAL(&stateMux);
  bool gotStatus = false;
  bool ok = execute2WByDstLocked(dst, p, 8, &gotStatus);
  if (ok && !gotStatus) {
    portENTER_CRITICAL(&stateMux);
    int idx2 = findBlindLocked(dst);
    if (idx2 >= 0) blinds[idx2].nextPollMs = (millis() + 2000UL) | 1UL;
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

bool scanPairedDevices(DiscoveredDevice *out, uint8_t maxOut, uint8_t &count) {
  count = 0;
  if (!hasKey() || !out || maxOut == 0) return false;
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;

  for (int ch = 0; ch < 3; ch++) {
    feedWdtSafe();
    uint8_t nonce[6], mac[6];
    esp_fill_random(nonce, 6);
    const uint8_t cmdByte = 0x2A;
    if (!iohc::create2WHmac(&cmdByte, 1, nonce, iohc_store::systemKey, mac)) return false;

    iohc::Frame req{};
    req.ctrl0 = 0xC0;
    req.ctrl1 = 0x00;
    memcpy(req.dst, iohc::BROADCAST_DISCOVER, 3);
    memcpy(req.src, getSrcAddr(), 3);
    req.cmd = 0x2A;
    memcpy(req.data, nonce, 6);
    memcpy(req.data + 6, mac, 6);
    req.dataLen = 12;

    if (!phy::transmitFrame(req, ch, PREAMBLE_START_BITS)) return false;

    uint32_t endMs = millis() + 1200;
    int listenCh = (ch + 1) % 3;
    if (!phy::switchChannel(listenCh)) return false;
    uint32_t lastSwitch = micros();

    while ((int32_t)(endMs - millis()) > 0) {
      if (!isReady()) return false;
      feedWdtSafe();
      if (phy::pending()) {
        float rssi = 0;
        iohc::Frame f{};
        if (phy::captureFastPacket(rssi, f) && f.cmd == 0x2B && f.dataLen >= 7) {
          bool dup = false;
          for (uint8_t j = 0; j < count; j++) {
            if (memcmp(out[j].dst, f.src, 3) == 0) { dup = true; break; }
          }
          if (!dup && count < maxOut) {
            uint16_t typeWord = (uint16_t)(((uint16_t)f.data[0] << 8) | f.data[1]);
            uint16_t devType = typeWord >> 6;
            uint8_t subType = (uint8_t)(typeWord & 0x3F);
            uint8_t mfr = f.data[5];
            DiscoveredDevice &d = out[count++];
            memcpy(d.dst, f.src, 3);
            d.devType = devType;
            d.subType = subType;
            d.mfr = mfr;
            d.rssi = rssi;
            d.hasTilt = iohc_codec::isTiltDevType(devType);
            d.fromPassive = false;
            char hex[8];
            iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
            Serial.printf("{\"evt\":\"scan_dev\",\"dst\":\"%s\",\"type\":%u,\"sub\":%u,\"mfr\":%u,\"rssi\":%.1f}\n",
                          hex, devType, subType, mfr, rssi);
          }
        }
      } else if ((uint32_t)(micros() - lastSwitch) >= phy::HOP_DWELL_US) {
        if (phy::preambleDetected()) {
          vTaskDelay(pdMS_TO_TICKS(15));
        } else {
          listenCh = (listenCh + 1) % 3;
          if (!isReady() || !phy::switchChannel(listenCh)) return false;
          lastSwitch = micros();
        }
      }
      taskYIELD();
    }
  }

  for (uint8_t i = 0; i < count; i++) {
    feedWdtSafe();
    bool tiltDetected = false;
    if (pollByDstLocked(out[i].dst, &tiltDetected)) {
      out[i].hasTilt = tiltDetected;
    }
    taskYIELD();
  }
  return isReady();
}

bool pairNewDevice(DiscoveredDevice &outDev) {
  if (!hasKey()) return false;
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;

  iohc::Frame found{};
  float foundRssi = 0;
  int foundCh = -1;

  for (int round = 0; round < 3 && foundCh < 0; round++) {
    for (int ch = 0; ch < 3 && foundCh < 0; ch++) {
      feedWdtSafe();
      iohc::Frame disc{};
      disc.ctrl0 = 0xC0;
      disc.ctrl1 = 0x00;
      memcpy(disc.dst, iohc::BROADCAST_DISCOVER, 3);
      memcpy(disc.src, getSrcAddr(), 3);
      disc.cmd = 0x28;
      disc.dataLen = 0;
      if (!phy::transmitFrame(disc, ch, PREAMBLE_START_BITS)) return false;

      uint32_t endMs = millis() + 1100;
      int listenCh = (ch + 1) % 3;
      if (!phy::switchChannel(listenCh)) return false;
      uint32_t lastSw = micros();
      while ((int32_t)(endMs - millis()) > 0) {
        if (!isReady()) return false;
        feedWdtSafe();
        if (phy::pending()) {
          float rssi = 0;
          iohc::Frame f{};
          if (phy::captureFastPacket(rssi, f) && f.cmd == 0x29 && f.dataLen >= 7) {
            found = f;
            foundRssi = rssi;
            foundCh = listenCh;
            break;
          }
        } else if ((uint32_t)(micros() - lastSw) >= phy::HOP_DWELL_US) {
          if (phy::preambleDetected()) {
            vTaskDelay(pdMS_TO_TICKS(15));
          } else {
            listenCh = (listenCh + 1) % 3;
            if (!isReady() || !phy::switchChannel(listenCh)) return false;
            lastSw = micros();
          }
        }
        taskYIELD();
      }
    }
  }

  if (foundCh < 0) return false;

  uint8_t devId[3];
  memcpy(devId, found.src, 3);
  uint16_t typeWord = (uint16_t)(((uint16_t)found.data[0] << 8) | found.data[1]);

  iohc::Frame cfm{};
  cfm.ctrl0 = 0x40;
  cfm.ctrl1 = 0x00;
  memcpy(cfm.dst, devId, 3);
  memcpy(cfm.src, getSrcAddr(), 3);
  cfm.cmd = 0x2C;
  cfm.dataLen = 0;
  if (!phy::transmitFrame(cfm, foundCh, PREAMBLE_START_BITS)) return false;
  iohc::Frame tmp{};
  float tmpRssi = 0;
  if (!phy::waitForFrame(devId, 0x2D, 300, tmp, tmpRssi) && !isReady()) return false;
  vTaskDelay(pdMS_TO_TICKS(250));

  bool keyOk = false;
  for (int attempt = 0; attempt < 3 && !keyOk; attempt++) {
    feedWdtSafe();
    int ch = (foundCh + attempt) % 3;
    iohc::Frame ki{};
    ki.ctrl0 = 0x40;
    ki.ctrl1 = 0x20;
    memcpy(ki.dst, devId, 3);
    memcpy(ki.src, getSrcAddr(), 3);
    ki.cmd = 0x31;
    ki.dataLen = 0;
    if (!phy::transmitFrame(ki, ch, PREAMBLE_START_BITS)) return false;

    iohc::Frame chF{};
    float r1 = 0;
    if (!phy::waitForFrame(devId, 0x3C, 450, chF, r1) || chF.dataLen < 6) {
      vTaskDelay(pdMS_TO_TICKS(150));
      continue;
    }

    iohc::Frame kt{};
    kt.ctrl0 = 0x00;
    kt.ctrl1 = 0x20;
    memcpy(kt.dst, devId, 3);
    memcpy(kt.src, getSrcAddr(), 3);
    kt.cmd = 0x32;
    const uint8_t kiCmd = 0x31;
    if (!iohc::cryptKey2W(&kiCmd, 1, chF.data, iohc_store::systemKey, kt.data)) return false;
    kt.dataLen = 16;
    if (!phy::transmitFrame(kt, ch, PREAMBLE_RESP_BITS)) return false;

    iohc::Frame nextF{};
    float r2 = 0;
    if (!phy::waitForFrame(devId, 0xFF, 500, nextF, r2)) continue;
    if (nextF.cmd == 0x3C && nextF.dataLen >= 6) {
      uint8_t tr[17];
      tr[0] = 0x32;
      memcpy(tr + 1, kt.data, 16);
      iohc::Frame auth{};
      auth.ctrl0 = 0x00;
      auth.ctrl1 = 0x00;
      memcpy(auth.dst, devId, 3);
      memcpy(auth.src, getSrcAddr(), 3);
      auth.cmd = 0x3D;
      if (!iohc::create2WHmac(tr, 17, nextF.data, iohc_store::systemKey, auth.data)) return false;
      auth.dataLen = 6;
      if (!phy::transmitFrame(auth, ch, PREAMBLE_RESP_BITS)) return false;
      if (phy::waitForFrame(devId, 0x33, 500, nextF, r2)) keyOk = true;
    } else if (nextF.cmd == 0x33) {
      keyOk = true;
    }
  }

  if (keyOk) {
    vTaskDelay(pdMS_TO_TICKS(200));
    iohc::Frame cfg{};
    cfg.ctrl0 = 0x40;
    cfg.ctrl1 = 0x20;
    memcpy(cfg.dst, devId, 3);
    memcpy(cfg.src, getSrcAddr(), 3);
    cfg.cmd = 0x6F;
    const uint8_t cfgData[5] = {0xE0, 0x10, 0x0A, 0x08, 0x00};
    memcpy(cfg.data, cfgData, 5);
    cfg.dataLen = 5;
    if (!phy::transmitFrame(cfg, foundCh, PREAMBLE_START_BITS)) return false;
    iohc::Frame ch6f{};
    float r6f = 0;
    if (phy::waitForFrame(devId, 0x3C, 400, ch6f, r6f) && ch6f.dataLen >= 6) {
      uint8_t tr[6] = {0x6F, 0xE0, 0x10, 0x0A, 0x08, 0x00};
      iohc::Frame auth{};
      auth.ctrl0 = 0x00;
      auth.ctrl1 = 0x00;
      memcpy(auth.dst, devId, 3);
      memcpy(auth.src, getSrcAddr(), 3);
      auth.cmd = 0x3D;
      if (!iohc::create2WHmac(tr, 6, ch6f.data, iohc_store::systemKey, auth.data)) return false;
      auth.dataLen = 6;
      if (!phy::transmitFrame(auth, foundCh, PREAMBLE_RESP_BITS)) return false;
      if (!phy::waitForFrame(devId, 0xFF, 300, ch6f, r6f) && !isReady()) return false;
    }

    memcpy(outDev.dst, devId, 3);
    outDev.devType = typeWord >> 6;
    outDev.subType = (uint8_t)(typeWord & 0x3F);
    outDev.mfr = found.data[5];
    outDev.rssi = foundRssi;
    outDev.hasTilt = iohc_codec::isTiltDevType(outDev.devType);
    outDev.fromPassive = false;
    bool tiltDetected = false;
    if (pollByDstLocked(devId, &tiltDetected)) outDev.hasTilt = tiltDetected;
  }
  return keyOk && isReady();
}

bool armKeyExtract(uint32_t windowMs) {
  RadioGuard guard;
  if (!guard.locked || !isReady()) return false;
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
