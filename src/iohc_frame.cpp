#include "iohc_frame.h"
#include <string.h>

namespace iohc {

uint16_t crc8408(const uint8_t *buf, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
    }
  }
  return crc;
}

size_t serializeFrame(const Frame &f, uint8_t *out, size_t maxOut) {
  if (!out || f.dataLen > sizeof(f.data)) return 0;
  size_t bodyLen = 8 + f.dataLen;
  size_t total = 1 + bodyLen + 2;
  if (total > maxOut || bodyLen > 31) return 0;
  out[0] = (uint8_t)((f.ctrl0 & 0xE0) | (bodyLen & 0x1F));
  out[1] = f.ctrl1;
  memcpy(out + 2, f.dst, 3);
  memcpy(out + 5, f.src, 3);
  out[8] = f.cmd;
  if (f.dataLen > 0) memcpy(out + 9, f.data, f.dataLen);
  uint16_t crc = crc8408(out, 1 + bodyLen);
  out[1 + bodyLen] = (uint8_t)(crc & 0xFF);
  out[1 + bodyLen + 1] = (uint8_t)((crc >> 8) & 0xFF);
  return total;
}

size_t encodeAirBits(const uint8_t *raw, size_t rawLen, uint8_t *air, size_t maxAir) {
  if (!raw || !air || !rawLen || rawLen > (SIZE_MAX - 7) / 10) return 0;
  size_t totalBits = rawLen * 10;
  size_t airLen = (totalBits + 7) / 8 + 1;
  if (airLen > maxAir) return 0;
  memset(air, 0xFF, airLen);
  size_t bitPos = 0;
  auto putBit = [&](int b) {
    if (b == 0) air[bitPos >> 3] &= (uint8_t)~(1u << (7 - (bitPos & 7)));
    bitPos++;
  };
  for (size_t i = 0; i < rawLen; i++) {
    putBit(0);
    for (int k = 0; k < 8; k++) putBit((raw[i] >> k) & 1);
    putBit(1);
  }
  return airLen;
}

bool decodeAirFrame(const uint8_t *air, size_t airLen, uint8_t *rawOut, size_t capacity,
                    size_t &rawLenOut, Frame &fOut) {
  rawLenOut = 0;
  if (!air || !rawOut || capacity < 11 || airLen > SIZE_MAX / 8) return false;
  size_t totalBits = airLen * 8;
  size_t pos = 0, n = 0, need = 34;
  auto getBit = [&](size_t idx) -> int {
    return (air[idx >> 3] >> (7 - (idx & 7))) & 1;
  };
  while (pos + 10 <= totalBits && n < 34) {
    if (getBit(pos) != 0 || getBit(pos + 9) != 1) return false;
    uint8_t v = 0;
    for (int k = 0; k < 8; k++) v |= (uint8_t)(getBit(pos + 1 + k) << k);
    rawOut[n++] = v;
    pos += 10;
    if (n == 1) {
      need = 1 + (v & 0x1F) + 2;
      if (need < 11 || need > capacity) return false;
    }
    if (n == need) break;
  }
  if (n != need) return false;
  if (crc8408(rawOut, n) != 0) return false;

  fOut.ctrl0 = rawOut[0];
  fOut.ctrl1 = rawOut[1];
  size_t off = 2;
  if ((fOut.ctrl1 & 0x03) == 0x03 && rawOut[2] == 0x0B && rawOut[3] == 0x01) off += 2;
  size_t bodyEnd = 1 + (fOut.ctrl0 & 0x1F);
  if (off + 7 > bodyEnd) return false;
  memcpy(fOut.dst, rawOut + off, 3);
  memcpy(fOut.src, rawOut + off + 3, 3);
  fOut.cmd = rawOut[off + 6];
  size_t suffix = (fOut.ctrl0 & 0x20) ? 8 : 0;
  if (off + 7 + suffix > bodyEnd) return false;
  size_t dlen = bodyEnd - (off + 7 + suffix);
  if (dlen > sizeof(fOut.data)) return false;
  fOut.dataLen = (uint8_t)dlen;
  if (dlen > 0) memcpy(fOut.data, rawOut + off + 7, dlen);
  rawLenOut = n;
  return true;
}

}  // namespace iohc
