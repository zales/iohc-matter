#pragma once

#include "iohc_frame.h"

namespace iohc_rf::phy {

inline constexpr uint32_t HOP_DWELL_US = 2700;
inline constexpr uint32_t BITRATE_BPS = 38400;
inline constexpr uint32_t WAKE_MS = 510;
inline constexpr uint8_t LOW_POWER = 0x20;
inline constexpr size_t startBits(bool lowPower) {
  return lowPower ? BITRATE_BPS * WAKE_MS / 1000U : 400U;
}

// The RF worker or a direct operation owns the radio mutex throughout a transaction.
bool initialize();
bool healthy();
bool pending();
int channel();
void holdChannel(uint32_t durationMs = 300);
bool preambleDetected();
bool switchChannel(int idx);
void hopIfIdle();
bool captureFastPacket(float &rssiOut, iohc::Frame &frameOut);
bool transmitFrame(const iohc::Frame &frame, int channel, size_t preambleBits);
bool waitForFrame(const uint8_t *expectedSrc, uint8_t expectedCmd, uint32_t timeoutMs,
                  iohc::Frame &outFrame, float &outRssi);

}  // namespace iohc_rf::phy
