#include "iohc_rf.h"
#include "iohc_jobs.h"
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_crypto.h"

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
static SemaphoreHandle_t radioMutex = nullptr;
static TaskHandle_t rfTaskHandle = nullptr;

// PHY constants
static constexpr uint32_t CHANNELS_HZ[3] = {868250000, 868950000, 869850000};
static constexpr uint32_t BITRATE_BPS = 38400;
static constexpr uint32_t DEVIATION_HZ = 19200;
static constexpr uint32_t RX_BW_HZ = 117300;
static constexpr int8_t TX_POWER_DBM = 14;
static constexpr uint16_t RX_PREAMBLE_BITS = 16;
static constexpr size_t CAPTURE_LEN = 48;
static constexpr size_t PREAMBLE_RESP_BITS = 136;
static constexpr size_t PREAMBLE_START_BITS = 400;
static constexpr size_t PREAMBLE_COLD_BITS = 400;
static constexpr uint32_t HOP_DWELL_US = 2700;
static constexpr uint32_t PREAMBLE_LINGER_MS = 18;
static constexpr uint32_t SESSION_HOLD_MS = 300;
static constexpr uint32_t BG_POLL_STALE_MS = 180000UL;   // Self-heal stale blind state after 3 min
static constexpr uint32_t BG_POLL_SPACING_MS = 30000UL;  // At most 1 background poll every 30 s
static uint8_t SYNC_BYTES[3] = {0x57, 0xFD, 0x99};

static SX1262 radio = new Module(PIN_LORA_CS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);

static volatile bool dioFired = false;
static volatile uint32_t dioUs = 0;
static int channelIdx = 1;
static uint32_t lastHopUs = 0;
static uint32_t holdChannelUntilMs = 0;

static uint32_t txCount = 0;
static uint32_t rxCount = 0;
static uint32_t lastRfActivityMs = 0;
static uint32_t lastBgPollMs = 0;
static uint8_t bgPollCursor = 0;
static float lastRssi = 0.0f;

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

static inline void feedWdtSafe() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

struct RadioGuard {
  bool locked = false;
  explicit RadioGuard(TickType_t waitTicks = portMAX_DELAY) {
    if (radioMutex) locked = (xSemaphoreTake(radioMutex, waitTicks) == pdTRUE);
    else locked = true;
  }
  ~RadioGuard() {
    if (locked && radioMutex) xSemaphoreGive(radioMutex);
  }
};

// ============================================================================
// ISR & Low-level SX1262 helpers (caller holds radioMutex)
// ============================================================================
static void IRAM_ATTR onDio1() {
  if (!dioFired) {
    dioUs = micros();
    dioFired = true;
  }
}

static int findBlindLocked(const uint8_t dst[3]) {
  for (uint8_t i = 0; i < blindCount; i++) {
    if (memcmp(blinds[i].dst, dst, 3) == 0) return i;
  }
  return -1;
}

static void fastRearmRx() {
  radio.clearIrqStatus();
  const uint8_t poison[2] = {0xFF, 0xFF};
  radio.writeBuffer(poison, 2, 0x00);
  radio.setBufferBaseAddress(0x00, 0x00);
  dioFired = false;
  radio.setRx(RADIOLIB_SX126X_RX_TIMEOUT_INF);
}

static void startRx() {
  dioFired = false;
  uint16_t irqMask = RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID |
                     RADIOLIB_SX126X_IRQ_RX_DONE |
                     RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED;
  uint16_t dio1Mask = RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID |
                      RADIOLIB_SX126X_IRQ_RX_DONE;
  radio.setDioIrqParams(irqMask, dio1Mask);
  fastRearmRx();
}

static void switchChannel(int idx) {
  channelIdx = idx % 3;
  radio.standby(RADIOLIB_SX126X_STANDBY_XOSC);
  radio.setFrequency(CHANNELS_HZ[channelIdx], true);
  startRx();
  lastHopUs = micros();
}

static bool decodeFirstUartByte(const uint8_t raw[2], uint8_t &out) {
  uint16_t w = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
  if (((w >> 15) & 1) != 0 || ((w >> 6) & 1) != 1) return false;
  uint8_t v = 0;
  for (int k = 0; k < 8; k++) v |= (uint8_t)(((w >> (14 - k)) & 1) << k);
  out = v;
  return true;
}

static bool captureFastPacket(float &rssiOut, iohc::Frame &frameOut) {
  uint32_t tSyncUs = dioUs;
  uint16_t irq = radio.getIrqFlags();
  if (!(irq & (RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID | RADIOLIB_SX126X_IRQ_RX_DONE))) {
    dioFired = false;
    return false;
  }

  while ((uint32_t)(micros() - tSyncUs) < 700) delayMicroseconds(20);
  rssiOut = radio.getRSSI(false);

  uint8_t hdr[2] = {0xFF, 0xFF};
  radio.readBuffer(hdr, 2, 0x00);

  uint8_t ctrl0 = 0;
  bool hdrValid = decodeFirstUartByte(hdr, ctrl0);
  if (!hdrValid && hdr[0] == 0xFF && hdr[1] == 0xFF) {
    while ((uint32_t)(micros() - tSyncUs) < 1800) delayMicroseconds(40);
    radio.readBuffer(hdr, 2, 0x00);
    hdrValid = decodeFirstUartByte(hdr, ctrl0);
  }

  if (!hdrValid) {
    radio.standby(RADIOLIB_SX126X_STANDBY_XOSC);
    fastRearmRx();
    return false;
  }

  size_t bodyLen = ctrl0 & 0x1F;
  size_t totalFrameBytes = 1 + bodyLen + 2;
  size_t needBytes = ((totalFrameBytes * 10) + 7) / 8;
  if (needBytes > CAPTURE_LEN) needBytes = CAPTURE_LEN;

  uint32_t waitUs = (uint32_t)needBytes * 209 + 350;
  while ((uint32_t)(micros() - tSyncUs) < waitUs) {
    if (radio.getIrqFlags() & RADIOLIB_SX126X_IRQ_RX_DONE) break;
    delayMicroseconds(30);
  }

  uint8_t air[CAPTURE_LEN];
  radio.standby(RADIOLIB_SX126X_STANDBY_XOSC);
  radio.readBuffer(air, (uint8_t)needBytes, 0x00);
  fastRearmRx();

  uint8_t rawOut[36];
  size_t rawLenOut = 0;
  bool ok = iohc::decodeAirFrame(air, needBytes, rawOut, rawLenOut, frameOut);
  if (ok) {
    portENTER_CRITICAL(&stateMux);
    rxCount++;
    lastRfActivityMs = millis();
    lastRssi = rssiOut;
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

static bool transmitFrame(const iohc::Frame &f, int chIdx, size_t preambleBits) {
  uint8_t raw[36];
  size_t rawLen = iohc::serializeFrame(f, raw, sizeof(raw));
  if (rawLen == 0) return false;
  uint8_t air[64];
  size_t airLen = iohc::encodeAirBits(raw, rawLen, air, sizeof(air));
  if (airLen == 0) return false;

  radio.standby(RADIOLIB_SX126X_STANDBY_XOSC);
  if (chIdx != channelIdx) {
    channelIdx = chIdx % 3;
    radio.setFrequency(CHANNELS_HZ[channelIdx], true);
  }
  radio.setPreambleLength(preambleBits);
  radio.fixedPacketLengthMode(airLen);

  int st = radio.transmit(air, airLen);
  if (st == RADIOLIB_ERR_NONE) {
    portENTER_CRITICAL(&stateMux);
    txCount++;
    lastRfActivityMs = millis();
    portEXIT_CRITICAL(&stateMux);
  }

  radio.setPreambleLength(RX_PREAMBLE_BITS);
  radio.fixedPacketLengthMode(CAPTURE_LEN);
  startRx();
  holdChannelUntilMs = millis() + SESSION_HOLD_MS;
  return st == RADIOLIB_ERR_NONE;
}

static bool waitForFrame(const uint8_t *expectedSrc, uint8_t expectedCmd, uint32_t timeoutMs,
                         iohc::Frame &outFrame, float &outRssi) {
  uint32_t deadline = millis() + timeoutMs;
  uint8_t spin = 0;
  while ((int32_t)(deadline - millis()) > 0) {
    if (!dioFired) {
      delayMicroseconds(80);
      if ((++spin & 0x0F) == 0) {
        feedWdtSafe();
        taskYIELD();
      }
      continue;
    }
    iohc::Frame f{};
    float rssi = 0;
    if (captureFastPacket(rssi, f)) {
      bool srcOk = (!expectedSrc) || (memcmp(f.src, expectedSrc, 3) == 0);
      bool cmdOk = (expectedCmd == 0xFF) || (f.cmd == expectedCmd);
      if (srcOk && cmdOk) {
        outFrame = f;
        outRssi = rssi;
        return true;
      }
    }
  }
  return false;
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

static void applyStatusFrame(const uint8_t src[3], uint8_t cmd, const uint8_t *d, uint8_t dlen, float rssi) {
  iohc_codec::ParsedStatus ps{};
  if (!iohc_codec::parseStatusPayload(cmd, d, dlen, ps)) return;

  int idx = -1;
  portENTER_CRITICAL(&stateMux);
  idx = findBlindLocked(src);
  if (idx >= 0) {
    BlindInfo &b = blinds[idx];
    b.seen = true;
    b.pollFailures = 0;
    b.lastSeenMs = millis();
    b.state = ps.state;
    b.rssi = rssi;
    if (ps.pos >= 0) b.pos = ps.pos;
    if (ps.targetPos >= 0) b.targetPos = ps.targetPos;
    if (ps.tilt >= 0) b.tilt = ps.tilt;
    if (ps.targetTilt >= 0) b.targetTilt = ps.targetTilt;
    else if (ps.state != 4 && ps.tilt >= 0) b.targetTilt = ps.tilt;

    if (ps.state == 4) {
      uint32_t waitMs = (ps.remS > 0 && ps.remS < 60) ? ((uint32_t)(ps.remS + 2) * 1000UL) : 3500UL;
      if (waitMs < 2500UL) waitMs = 2500UL;
      b.nextPollMs = (millis() + waitMs) | 1UL;
    } else {
      b.nextPollMs = 0;
    }
  }
  portEXIT_CRITICAL(&stateMux);

  if (idx < 0) {
    recordSniffed(src, rssi, ps.tilt >= 0);
    return;
  }
  if (onBlindStatus) onBlindStatus((uint8_t)idx);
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
    if (!transmitFrame(cmd, ch, PREAMBLE_START_BITS)) continue;

    iohc::Frame chFrame{};
    float rssiCh = 0;
    if (!waitForFrame(dst, 0x3C, 350, chFrame, rssiCh) || chFrame.dataLen < 6) {
      vTaskDelay(pdMS_TO_TICKS(80));
      continue;
    }

    iohc::Frame auth{};
    auth.ctrl0 = 0x00;
    auth.ctrl1 = 0x00;
    memcpy(auth.dst, dst, 3);
    memcpy(auth.src, getSrcAddr(), 3);
    auth.cmd = 0x3D;
    iohc::create2WHmac(transcript, 1 + payloadLen, chFrame.data, iohc_store::systemKey, auth.data);
    auth.dataLen = 6;
    transmitFrame(auth, ch, PREAMBLE_RESP_BITS);

    iohc::Frame ans{};
    float rssiAns = 0;
    if (waitForFrame(dst, 0xFF, 400, ans, rssiAns)) {
      if (ans.cmd == 0x04 && ans.dataLen >= 6) {
        if (gotStatusOut) *gotStatusOut = true;
        applyStatusFrame(dst, ans.cmd, ans.data, ans.dataLen, rssiAns);
        return true;
      }
      return false;
    }
    return true;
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
    if (!transmitFrame(req, ch, PREAMBLE_START_BITS)) continue;
    iohc::Frame ans{};
    float rssi = 0;
    if (waitForFrame(dst, 0xFF, 400, ans, rssi)) {
      if (ans.cmd == 0x3C && ans.dataLen >= 6 && hasKey()) {
        uint8_t tr[5] = {req.cmd, req.data[0], req.data[1], req.data[2], req.data[3]};
        iohc::Frame auth{};
        auth.ctrl0 = 0x00;
        memcpy(auth.dst, dst, 3);
        memcpy(auth.src, getSrcAddr(), 3);
        auth.cmd = 0x3D;
        iohc::create2WHmac(tr, 5, ans.data, iohc_store::systemKey, auth.data);
        auth.dataLen = 6;
        transmitFrame(auth, ch, PREAMBLE_RESP_BITS);
        if (!waitForFrame(dst, 0xFF, 400, ans, rssi)) continue;
      }
      if (ans.cmd == 0x04 && ans.dataLen >= 6) {
        if (hasTiltOut) {
          bool tiltPresent = (ans.dataLen >= 15 && ans.data[12] == 0x20 &&
                              iohc_codec::wireToOpenPct((uint16_t)(((uint16_t)ans.data[13] << 8) | ans.data[14])) >= 0);
          *hasTiltOut = tiltPresent;
        }
        applyStatusFrame(dst, ans.cmd, ans.data, ans.dataLen, rssi);
        return true;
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
  return pollByDstLocked(dst);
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
      blinds[idx].nextPollMs = millis() + 2500UL;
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
      blinds[idx].nextPollMs = millis() + 2500UL;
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
    if (idx < blindCount) blinds[idx].nextPollMs = millis() + 1200UL;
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
      blinds[idx].nextPollMs = millis() + 2500UL;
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
    if (idx < blindCount) blinds[idx].nextPollMs = millis() + 2000UL;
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
    transmitFrame(ack, rxCh, PREAMBLE_RESP_BITS);
    holdChannelUntilMs = millis() + 5000;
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
    transmitFrame(chF, rxCh, PREAMBLE_RESP_BITS);
    holdChannelUntilMs = millis() + 5000;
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
      transmitFrame(cfm, rxCh, PREAMBLE_RESP_BITS);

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
    transmitFrame(r, rxCh, PREAMBLE_RESP_BITS);
  } else if (f.cmd == 0x3C && extCtx.state == ExtractState::SENT_NODE_VERIFY_RESP && f.dataLen >= 6) {
    uint8_t tr[4] = {0x37, extCtx.throwawayId[0], extCtx.throwawayId[1], extCtx.throwawayId[2]};
    iohc::Frame r{};
    r.ctrl0 = 0x80;
    memcpy(r.dst, f.src, 3);
    memcpy(r.src, extCtx.throwawayId, 3);
    r.cmd = 0x3D;
    iohc::create2WHmac(tr, 4, f.data, extCtx.recoveredKey, r.data);
    r.dataLen = 6;
    transmitFrame(r, rxCh, PREAMBLE_RESP_BITS);
  }
}

static bool processJobsAndRxLocked() {
  uint32_t now = millis();

  // 0. Key extraction delayed 0x29 reply & auto-disarm timeout
  if (extCtx.state != ExtractState::DISARMED) {
    if (extCtx.discoverPending && (int32_t)(now - extCtx.discoverDueMs) >= 0) {
      extCtx.discoverPending = false;
      transmitFrame(extCtx.discoverFrame, extCtx.discoverChan, PREAMBLE_COLD_BITS);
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
  int dueIdx = -1;
  portENTER_CRITICAL(&stateMux);
  for (uint8_t i = 0; i < blindCount; i++) {
    if (blinds[i].nextPollMs != 0 && (int32_t)(now - blinds[i].nextPollMs) >= 0) {
      blinds[i].nextPollMs = 0;
      dueIdx = i;
      break;
    }
  }
  portEXIT_CRITICAL(&stateMux);
  if (dueIdx >= 0) {
    if (!pollBlindLocked((uint8_t)dueIdx)) {
      portENTER_CRITICAL(&stateMux);
      bool lost = failedFollowUp(blinds[dueIdx], millis());
      portEXIT_CRITICAL(&stateMux);
      if (lost && onBlindStatus) onBlindStatus((uint8_t)dueIdx);
    }
    return true;
  }

  // 2b. Gentle round-robin background poll to self-heal missed passive 0x71 broadcasts
  if (extCtx.state == ExtractState::DISARMED && hasKey() &&
      now > 30000UL && (now - lastBgPollMs) >= BG_POLL_SPACING_MS) {
    int bgIdx = -1;
    char bgName[14] = "";
    portENTER_CRITICAL(&stateMux);
    bool anyMoving = false;
    for (uint8_t i = 0; i < blindCount; i++) {
      if (blinds[i].state == 4 || blinds[i].nextPollMs != 0) { anyMoving = true; break; }
    }
    if (!anyMoving && blindCount > 0) {
      for (uint8_t n = 0; n < blindCount; n++) {
        uint8_t idx = (uint8_t)((bgPollCursor + n) % blindCount);
        uint32_t lastAct = (blinds[idx].lastSeenMs > blinds[idx].lastPollMs)
                               ? blinds[idx].lastSeenMs
                               : blinds[idx].lastPollMs;
        if (lastAct == 0 || (now - lastAct) >= BG_POLL_STALE_MS) {
          bgPollCursor = (uint8_t)((idx + 1) % blindCount);
          bgIdx = idx;
          memcpy(bgName, blinds[idx].name, sizeof(bgName));
          break;
        }
      }
    }
    portEXIT_CRITICAL(&stateMux);
    lastBgPollMs = now;
    if (bgIdx >= 0) {
      bool ok = pollBlindLocked((uint8_t)bgIdx);
      Serial.printf("[RF BGPOLL] idx=%d (%s) -> ok=%d\n", bgIdx, bgName, ok ? 1 : 0);
      return true;
    }
  }

  // 3. Unsolicited RF frames (key extraction responder + 0x71 / 0x04 status broadcasts)
  if (dioFired) {
    int rxCh = channelIdx;
    iohc::Frame f{};
    float rssi = 0;
    if (captureFastPacket(rssi, f)) {
      holdChannelUntilMs = millis() + SESSION_HOLD_MS;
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
  if ((int32_t)(millis() - holdChannelUntilMs) >= 0 &&
      (uint32_t)(micros() - lastHopUs) >= HOP_DWELL_US) {
    uint16_t irq = radio.getIrqFlags();
    if (irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) {
      radio.clearIrqStatus(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
      holdChannelUntilMs = millis() + PREAMBLE_LINGER_MS;
    } else {
      switchChannel((channelIdx + 1) % 3);
    }
  }
  return false;
}

static void rfTaskEntry(void *arg) {
  (void)arg;
  esp_task_wdt_add(nullptr);
  for (;;) {
    esp_task_wdt_reset();
    bool busy = false;
    {
      RadioGuard guard(pdMS_TO_TICKS(50));
      if (guard.locked) {
        busy = processJobsAndRxLocked();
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

bool hasKey() { return iohc_store::hasSystemKey; }
const uint8_t *getSrcAddr() { return iohc_store::srcAddr; }

bool setKeyHex(const char *keyHex, const char *srcHex) {
  uint8_t k[16];
  if (!iohc_codec::parseHex(keyHex, k, 16)) return false;
  RadioGuard guard;
  uint8_t a[3];
  if (!srcHex || !srcHex[0]) return iohc_store::saveKeyAndSrc(k, getSrcAddr());
  if (!iohc_codec::parseHex(srcHex, a, 3)) return false;
  return iohc_store::saveKeyAndSrc(k, a);
}

void reloadFromStore() {
  RadioGuard guard;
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
    blinds[i].state = 5;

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
  bool ok = blindIdx < blindCount && jobQueue.push({blindIdx, type, value});
  portEXIT_CRITICAL(&stateMux);
  if (!ok) Serial.printf("[RF] Rejected job idx=%u type=%u\n", blindIdx, (unsigned)type);
  return ok;
}

bool enqueueSceneAll(const char *scene) {
  portENTER_CRITICAL(&stateMux);
  bool ok = jobQueue.scene(scene, blinds, blindCount);
  portEXIT_CRITICAL(&stateMux);
  if (!ok) Serial.println("[RF] Scene rejected (invalid scene, no blinds or queue full)");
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

DiagStats getDiagStats() {
  DiagStats s{};
  portENTER_CRITICAL(&stateMux);
  s.txCount = txCount;
  s.rxCount = rxCount;
  s.lastRfActivityMs = lastRfActivityMs;
  s.lastRssi = lastRssi;
  portEXIT_CRITICAL(&stateMux);
  return s;
}

bool begin() {
  if (!radioMutex) radioMutex = xSemaphoreCreateMutex();
  boardPreRadioInit();
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI, PIN_LORA_CS);
  radio.tcxoVoltage = LORA_TCXO_VOLT;
  ConfigFSK_t config;
  config.frequency = CHANNELS_HZ[channelIdx];
  config.bitRate = BITRATE_BPS;
  config.frequencyDeviation = DEVIATION_HZ;
  config.receiverBandwidth = RX_BW_HZ;
  config.power = TX_POWER_DBM;
  config.preambleLength = RX_PREAMBLE_BITS;
  if (radio.beginFSK(config) != RADIOLIB_ERR_NONE ||
      radio.setStandbyXOSC(true) != RADIOLIB_ERR_NONE ||
      radio.setDio2AsRfSwitch() != RADIOLIB_ERR_NONE ||
      radio.setDataShaping(RADIOLIB_SHAPING_NONE) != RADIOLIB_ERR_NONE ||
      radio.setCRC(0) != RADIOLIB_ERR_NONE ||
      radio.setWhitening(false) != RADIOLIB_ERR_NONE ||
      radio.setSyncWord(SYNC_BYTES, sizeof(SYNC_BYTES)) != RADIOLIB_ERR_NONE ||
      radio.fixedPacketLengthMode(CAPTURE_LEN) != RADIOLIB_ERR_NONE) {
    return false;
  }
  radio.setIrqAction(onDio1);

  reloadFromStore();
  if (!iohc::cryptoSelfTest()) {
    Serial.println("{\"evt\":\"fatal\",\"err\":\"crypto_selftest_failed\"}");
    return false;
  }
  switchChannel(1);
  return true;
}

bool startTask() {
  if (rfTaskHandle != nullptr) return true;
  BaseType_t rc = xTaskCreatePinnedToCore(rfTaskEntry, "iohc_rf", 4096, nullptr, 2, &rfTaskHandle, 1);
  return rc == pdPASS;
}

bool testCommandByDst(const uint8_t dst[3], const char *action) {
  if (!action) return false;
  RadioGuard guard;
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
    return pollByDstLocked(dst);
  }
  return false;
}

bool testPosByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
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
      blinds[idx].nextPollMs = millis() + 2500UL;
    }
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

bool testTiltByDst(const uint8_t dst[3], int openPct) {
  RadioGuard guard;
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
    if (idx2 >= 0) blinds[idx2].nextPollMs = millis() + 2000UL;
    portEXIT_CRITICAL(&stateMux);
  }
  return ok;
}

uint8_t scanPairedDevices(DiscoveredDevice *out, uint8_t maxOut) {
  if (!hasKey() || !out || maxOut == 0) return 0;
  RadioGuard guard;
  uint8_t count = 0;

  for (int ch = 0; ch < 3; ch++) {
    feedWdtSafe();
    uint8_t nonce[6], mac[6];
    esp_fill_random(nonce, 6);
    const uint8_t cmdByte = 0x2A;
    iohc::create2WHmac(&cmdByte, 1, nonce, iohc_store::systemKey, mac);

    iohc::Frame req{};
    req.ctrl0 = 0xC0;
    req.ctrl1 = 0x00;
    memcpy(req.dst, iohc::BROADCAST_DISCOVER, 3);
    memcpy(req.src, getSrcAddr(), 3);
    req.cmd = 0x2A;
    memcpy(req.data, nonce, 6);
    memcpy(req.data + 6, mac, 6);
    req.dataLen = 12;

    transmitFrame(req, ch, PREAMBLE_START_BITS);

    uint32_t endMs = millis() + 1200;
    int listenCh = (ch + 1) % 3;
    switchChannel(listenCh);
    uint32_t lastSwitch = micros();

    while ((int32_t)(endMs - millis()) > 0) {
      feedWdtSafe();
      if (dioFired) {
        float rssi = 0;
        iohc::Frame f{};
        if (captureFastPacket(rssi, f) && f.cmd == 0x2B && f.dataLen >= 7) {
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
      } else if ((uint32_t)(micros() - lastSwitch) >= HOP_DWELL_US) {
        uint16_t irq = radio.getIrqFlags();
        if (irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) {
          radio.clearIrqStatus(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
          vTaskDelay(pdMS_TO_TICKS(15));
        } else {
          listenCh = (listenCh + 1) % 3;
          switchChannel(listenCh);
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
  return count;
}

bool pairNewDevice(DiscoveredDevice &outDev) {
  if (!hasKey()) return false;
  RadioGuard guard;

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
      transmitFrame(disc, ch, PREAMBLE_START_BITS);

      uint32_t endMs = millis() + 1100;
      int listenCh = (ch + 1) % 3;
      switchChannel(listenCh);
      uint32_t lastSw = micros();
      while ((int32_t)(endMs - millis()) > 0) {
        feedWdtSafe();
        if (dioFired) {
          float rssi = 0;
          iohc::Frame f{};
          if (captureFastPacket(rssi, f) && f.cmd == 0x29 && f.dataLen >= 7) {
            found = f;
            foundRssi = rssi;
            foundCh = listenCh;
            break;
          }
        } else if ((uint32_t)(micros() - lastSw) >= HOP_DWELL_US) {
          uint16_t irq = radio.getIrqFlags();
          if (irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) {
            radio.clearIrqStatus(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
            vTaskDelay(pdMS_TO_TICKS(15));
          } else {
            listenCh = (listenCh + 1) % 3;
            switchChannel(listenCh);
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
  transmitFrame(cfm, foundCh, PREAMBLE_START_BITS);
  iohc::Frame tmp{};
  float tmpRssi = 0;
  waitForFrame(devId, 0x2D, 300, tmp, tmpRssi);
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
    transmitFrame(ki, ch, PREAMBLE_START_BITS);

    iohc::Frame chF{};
    float r1 = 0;
    if (!waitForFrame(devId, 0x3C, 450, chF, r1) || chF.dataLen < 6) {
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
    iohc::cryptKey2W(&kiCmd, 1, chF.data, iohc_store::systemKey, kt.data);
    kt.dataLen = 16;
    transmitFrame(kt, ch, PREAMBLE_RESP_BITS);

    iohc::Frame nextF{};
    float r2 = 0;
    if (!waitForFrame(devId, 0xFF, 500, nextF, r2)) continue;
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
      iohc::create2WHmac(tr, 17, nextF.data, iohc_store::systemKey, auth.data);
      auth.dataLen = 6;
      transmitFrame(auth, ch, PREAMBLE_RESP_BITS);
      if (waitForFrame(devId, 0x33, 500, nextF, r2)) keyOk = true;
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
    transmitFrame(cfg, foundCh, PREAMBLE_START_BITS);
    iohc::Frame ch6f{};
    float r6f = 0;
    if (waitForFrame(devId, 0x3C, 400, ch6f, r6f) && ch6f.dataLen >= 6) {
      uint8_t tr[6] = {0x6F, 0xE0, 0x10, 0x0A, 0x08, 0x00};
      iohc::Frame auth{};
      auth.ctrl0 = 0x00;
      auth.ctrl1 = 0x00;
      memcpy(auth.dst, devId, 3);
      memcpy(auth.src, getSrcAddr(), 3);
      auth.cmd = 0x3D;
      iohc::create2WHmac(tr, 6, ch6f.data, iohc_store::systemKey, auth.data);
      auth.dataLen = 6;
      transmitFrame(auth, foundCh, PREAMBLE_RESP_BITS);
      waitForFrame(devId, 0xFF, 300, ch6f, r6f);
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
  return keyOk;
}

void armKeyExtract(uint32_t windowMs) {
  RadioGuard guard;
  extCtx = ExtractContext{};
  esp_fill_random(extCtx.throwawayId, 3);
  extCtx.throwawayId[0] |= 0x20;
  extCtx.state = ExtractState::ARMED_IDLE;
  extCtx.deadlineMs = millis() + windowMs;
  char hex[8];
  iohc_codec::toHexBuf(extCtx.throwawayId, 3, hex, sizeof(hex));
  Serial.printf("{\"evt\":\"extract_armed\",\"id\":\"%s\"}\n", hex);
}

void disarmKeyExtract() {
  RadioGuard guard;
  extCtx.state = ExtractState::DISARMED;
  extCtx.discoverPending = false;
}

const char *getExtractStateStr() {
  switch (extCtx.state) {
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
