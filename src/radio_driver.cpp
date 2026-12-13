#include "radio_driver.h"
#include "iohc_rf.h"
#include <atomic>
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include "board_config.h"

namespace iohc_rf {
namespace phy {

static portMUX_TYPE statsMux = portMUX_INITIALIZER_UNLOCKED;
// PHY constants
static constexpr uint32_t CHANNELS_HZ[3] = {868250000, 868950000, 869850000};
static constexpr uint32_t DEVIATION_HZ = 19200;
static constexpr uint32_t RX_BW_HZ = 117300;
static constexpr int8_t TX_POWER_DBM = 14;
static constexpr uint16_t RX_PREAMBLE_BITS = 16;
static constexpr size_t CAPTURE_LEN = 48;
static constexpr uint32_t PREAMBLE_LINGER_MS = 18;
static uint8_t SYNC_BYTES[3] = {0x57, 0xFD, 0x99};

static SX1262 radio = new Module(PIN_LORA_CS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);

static std::atomic_bool ready{false};
static portMUX_TYPE irqMux = portMUX_INITIALIZER_UNLOCKED;
static bool dioFired = false;
static uint32_t dioUs = 0;
static int channelIdx = 1;
static uint32_t lastHopUs = 0;
static uint32_t holdStartMs = 0;
static uint32_t holdDurationMs = 0;

static uint32_t txCount = 0;
static uint32_t rxCount = 0;
static uint32_t lastRfActivityMs = 0;
static float lastRssi = 0.0f;

static inline void feedWdtSafe() {
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

static void IRAM_ATTR onDio1() {
  portENTER_CRITICAL_ISR(&irqMux);
  if (!dioFired) {
    dioUs = micros();
    dioFired = true;
  }
  portEXIT_CRITICAL_ISR(&irqMux);
}

bool pending() {
  portENTER_CRITICAL(&irqMux);
  bool fired = dioFired;
  portEXIT_CRITICAL(&irqMux);
  return fired;
}

static void clearPending() {
  portENTER_CRITICAL(&irqMux);
  dioFired = false;
  portEXIT_CRITICAL(&irqMux);
}

bool healthy() { return ready.load(); }
int channel() { return channelIdx; }

void holdChannel(uint32_t durationMs) {
  holdStartMs = millis();
  holdDurationMs = durationMs;
}

static bool check(int status, const char *operation) {
  if (status == RADIOLIB_ERR_NONE) return true;
  ready = false;
  Serial.printf("[RF] %s failed: %d\n", operation, status);
  return false;
}

static bool fastRearmRx() {
  const uint8_t poison[2] = {0xFF, 0xFF};
  if (!check(radio.clearIrqStatus(), "clear IRQ") ||
      !check(radio.writeBuffer(poison, 2, 0x00), "reset FIFO") ||
      !check(radio.setBufferBaseAddress(0x00, 0x00), "FIFO address")) return false;
  clearPending();
  return check(radio.setRx(RADIOLIB_SX126X_RX_TIMEOUT_INF), "receive");
}

static bool startRx() {
  uint16_t irqMask = RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID |
                     RADIOLIB_SX126X_IRQ_RX_DONE |
                     RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED;
  uint16_t dio1Mask = RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID |
                      RADIOLIB_SX126X_IRQ_RX_DONE;
  return check(radio.setDioIrqParams(irqMask, dio1Mask), "IRQ mask") && fastRearmRx();
}

static bool standby() {
  return check(radio.standby(RADIOLIB_SX126X_STANDBY_XOSC), "standby");
}

static bool tune(int idx) {
  if (idx < 0 || idx >= 3 || !check(radio.setFrequency(CHANNELS_HZ[idx], true), "tune")) return false;
  channelIdx = idx;
  return true;
}

bool switchChannel(int idx) {
  if (!standby() || !tune(idx) || !startRx()) return false;
  lastHopUs = micros();
  return true;
}

static bool decodeFirstUartByte(const uint8_t raw[2], uint8_t &out) {
  uint16_t w = (uint16_t)(((uint16_t)raw[0] << 8) | raw[1]);
  if (((w >> 15) & 1) != 0 || ((w >> 6) & 1) != 1) return false;
  uint8_t v = 0;
  for (int k = 0; k < 8; k++) v |= (uint8_t)(((w >> (14 - k)) & 1) << k);
  out = v;
  return true;
}

bool captureFastPacket(float &rssiOut, iohc::Frame &frameOut) {
  portENTER_CRITICAL(&irqMux);
  uint32_t tSyncUs = dioUs;
  portEXIT_CRITICAL(&irqMux);
  uint16_t irq = radio.getIrqFlags();
  if (!(irq & (RADIOLIB_SX126X_IRQ_SYNC_WORD_VALID | RADIOLIB_SX126X_IRQ_RX_DONE))) {
    clearPending();
    return false;
  }

  while ((uint32_t)(micros() - tSyncUs) < 700) delayMicroseconds(20);
  rssiOut = radio.getRSSI(false);

  uint8_t hdr[2] = {0xFF, 0xFF};
  if (!check(radio.readBuffer(hdr, 2, 0x00), "read header")) return false;

  uint8_t ctrl0 = 0;
  bool hdrValid = decodeFirstUartByte(hdr, ctrl0);
  if (!hdrValid && hdr[0] == 0xFF && hdr[1] == 0xFF) {
    while ((uint32_t)(micros() - tSyncUs) < 1800) delayMicroseconds(40);
    if (!check(radio.readBuffer(hdr, 2, 0x00), "reread header")) return false;
    hdrValid = decodeFirstUartByte(hdr, ctrl0);
  }

  if (!hdrValid) {
    if (standby()) fastRearmRx();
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
  if (!standby() || !check(radio.readBuffer(air, (uint8_t)needBytes, 0x00), "read frame") ||
      !fastRearmRx()) return false;

  uint8_t rawOut[36];
  size_t rawLenOut = 0;
  bool ok = iohc::decodeAirFrame(air, needBytes, rawOut, sizeof(rawOut), rawLenOut, frameOut);
  if (ok) {
    portENTER_CRITICAL(&statsMux);
    rxCount++;
    lastRfActivityMs = millis();
    lastRssi = rssiOut;
    portEXIT_CRITICAL(&statsMux);
  }
  return ok;
}

static bool transmitPacket(const uint8_t *air, size_t airLen, size_t preambleBits) {
  if (preambleBits != startBits(true)) return check(radio.transmit(air, airLen), "transmit");

  // RadioLib 8.0's FSK timeout multiplies bits by 1,000,000 in 32 bits on ESP32.
  // The 510 ms wake preamble overflows that calculation. Wait for TX_DONE directly.
  if (!check(radio.startTransmit(air, airLen), "start wake TX")) return false;
  const uint32_t start = millis();
  vTaskDelay(pdMS_TO_TICKS(WAKE_MS - 20));
  while (!digitalRead(PIN_LORA_DIO1) && millis() - start < WAKE_MS + 100) taskYIELD();
  bool done = (radio.getIrqFlags() & RADIOLIB_SX126X_IRQ_TX_DONE) != 0;
  if (!check(radio.finishTransmit(), "finish wake TX")) return false;
  return check(done ? RADIOLIB_ERR_NONE : RADIOLIB_ERR_TX_TIMEOUT, "wake TX");
}

bool transmitFrame(const iohc::Frame &f, int chIdx, size_t preambleBits) {
  if (!healthy()) return false;
  uint8_t raw[36];
  size_t rawLen = iohc::serializeFrame(f, raw, sizeof(raw));
  if (rawLen == 0) return false;
  uint8_t air[64];
  size_t airLen = iohc::encodeAirBits(raw, rawLen, air, sizeof(air));
  if (airLen == 0) return false;

  bool sent = standby() && (chIdx == channelIdx || tune(chIdx)) &&
              check(radio.setPreambleLength(preambleBits), "TX preamble") &&
              check(radio.fixedPacketLengthMode(airLen), "TX length") &&
              transmitPacket(air, airLen, preambleBits);
  if (sent) {
    portENTER_CRITICAL(&statsMux);
    txCount++;
    lastRfActivityMs = millis();
    portEXIT_CRITICAL(&statsMux);
  }

  bool restored = check(radio.setPreambleLength(RX_PREAMBLE_BITS), "RX preamble") &&
                  check(radio.fixedPacketLengthMode(CAPTURE_LEN), "RX length") && startRx();
  holdChannel();
  return sent && restored;
}

bool waitForFrame(const uint8_t *expectedSrc, uint8_t expectedCmd, uint32_t timeoutMs,
                  iohc::Frame &outFrame, float &outRssi) {
  uint32_t deadline = millis() + timeoutMs;
  uint8_t spin = 0;
  while (healthy() && (int32_t)(deadline - millis()) > 0) {
    if (!pending()) {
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
      if (f.isTwoWay() && srcOk && cmdOk && memcmp(f.dst, iohc_store::srcAddr, 3) == 0) {
        outFrame = f;
        outRssi = rssi;
        return true;
      }
    }
  }
  return false;
}

bool preambleDetected() {
  if (!(radio.getIrqFlags() & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED)) return false;
  return check(radio.clearIrqStatus(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED), "clear preamble");
}

void hopIfIdle() {
  if (millis() - holdStartMs < holdDurationMs || micros() - lastHopUs < HOP_DWELL_US) return;
  holdDurationMs = 0;
  if (preambleDetected()) holdChannel(PREAMBLE_LINGER_MS);
  else if (healthy()) switchChannel((channelIdx + 1) % 3);
}

bool initialize() {
  static bool spiStarted = false;
  if (!spiStarted) {
    spiStarted = SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI, PIN_LORA_CS);
    if (!spiStarted) {
      Serial.println("[RF] SPI initialization failed");
      return false;
    }
  }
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

  if (!switchChannel(1)) return false;
  ready = true;
  return true;
}

}  // namespace phy

DiagStats getDiagStats() {
  using namespace phy;
  DiagStats s{};
  portENTER_CRITICAL(&statsMux);
  s.txCount = txCount;
  s.rxCount = rxCount;
  s.lastRfActivityMs = lastRfActivityMs;
  s.lastRssi = lastRssi;
  portEXIT_CRITICAL(&statsMux);
  return s;
}

}  // namespace iohc_rf
