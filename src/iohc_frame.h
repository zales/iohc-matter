#pragma once

#include <stddef.h>
#include <stdint.h>

namespace iohc {

struct Frame {
  uint8_t ctrl0 = 0;
  uint8_t ctrl1 = 0;
  uint8_t dst[3] = {0};
  uint8_t src[3] = {0};
  uint8_t cmd = 0;
  uint8_t data[24] = {0};
  uint8_t dataLen = 0;

  bool isTwoWay() const { return (ctrl0 & 0x20) == 0; }
};

// Pure protocol primitives (portable across ESP32 and host unit tests)
uint16_t crc8408(const uint8_t *buf, size_t len);
size_t serializeFrame(const Frame &f, uint8_t *out, size_t maxOut);
size_t encodeAirBits(const uint8_t *raw, size_t rawLen, uint8_t *air, size_t maxAir);
bool decodeAirFrame(const uint8_t *air, size_t airLen, uint8_t *rawOut, size_t capacity,
                    size_t &rawLenOut, Frame &fOut);

}  // namespace iohc
