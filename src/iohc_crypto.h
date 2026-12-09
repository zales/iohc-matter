#pragma once
// io-homecontrol framing, CRC-16 (0x8408), UART air codec, and AES-128 2W crypto.

#include <stddef.h>
#include <stdint.h>

namespace iohc {

inline constexpr uint8_t TRANSFER_KEY[16] = {
    0x34, 0xC3, 0x46, 0x6E, 0xD8, 0x8F, 0x4E, 0x8E,
    0x16, 0xAA, 0x47, 0x39, 0x49, 0x88, 0x43, 0x73
};

inline constexpr uint8_t BROADCAST_DISCOVER[3] = {0x00, 0x00, 0x3B};

struct Frame {
  uint8_t ctrl0 = 0;
  uint8_t ctrl1 = 0;
  uint8_t dst[3] = {0};
  uint8_t src[3] = {0};
  uint8_t cmd = 0;
  uint8_t data[24] = {0};
  uint8_t dataLen = 0;
};

// Pure protocol primitives (portable across ESP32 and host unit tests)
uint16_t crc8408(const uint8_t *buf, size_t len);
void computeChecksum(uint8_t byte, uint8_t &c1, uint8_t &c2);
void constructIv2W(const uint8_t *data, size_t len, const uint8_t challenge[6], uint8_t iv[16]);
size_t serializeFrame(const Frame &f, uint8_t *out, size_t maxOut);
size_t encodeAirBits(const uint8_t *raw, size_t rawLen, uint8_t *air, size_t maxAir);
bool decodeAirFrame(const uint8_t *air, size_t airLen, uint8_t *rawOut, size_t &rawLenOut, Frame &fOut);

// AES-128 2W crypto (ESP32 hardware AES when built under ESP-IDF/Arduino)
bool aes128EncryptBlock(const uint8_t in[16], const uint8_t key[16], uint8_t out[16]);
bool create2WHmac(const uint8_t *transcript, size_t len, const uint8_t challenge[6],
                  const uint8_t systemKey[16], uint8_t outMac[6]);
bool cryptKey2W(const uint8_t *ivData, size_t ivDataLen, const uint8_t challenge[6],
                const uint8_t inKey[16], uint8_t outKey[16]);
bool cryptoSelfTest();

}  // namespace iohc
