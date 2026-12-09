#include "iohc_crypto.h"
#include <string.h>

#if defined(ESP_PLATFORM)
#include <aes/esp_aes.h>
#endif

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

void computeChecksum(uint8_t byte, uint8_t &c1, uint8_t &c2) {
  uint8_t tmp = byte ^ c2;
  c2 = (uint8_t)((c1 & 0x7F) << 1);
  if ((c1 & 0x80) == 0) {
    if (tmp >= 128) c2 |= 1;
    c1 = c2;
    c2 = (uint8_t)(tmp << 1);
    return;
  }
  if (tmp >= 128) c2 |= 1;
  c1 = (uint8_t)(c2 ^ 0x55);
  c2 = (uint8_t)((tmp << 1) ^ 0x5B);
}

void constructIv2W(const uint8_t *data, size_t len, const uint8_t challenge[6], uint8_t iv[16]) {
  uint8_t c1 = 0, c2 = 0;
  for (size_t i = 0; i < len; i++) {
    computeChecksum(data[i], c1, c2);
    if (i < 8) iv[i] = data[i];
  }
  for (size_t i = len; i < 8; i++) iv[i] = 0x55;
  iv[8] = c1;
  iv[9] = c2;
  memcpy(iv + 10, challenge, 6);
}

size_t serializeFrame(const Frame &f, uint8_t *out, size_t maxOut) {
  uint8_t bodyLen = (uint8_t)(1 + 3 + 3 + 1 + f.dataLen);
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

bool decodeAirFrame(const uint8_t *air, size_t airLen, uint8_t *rawOut, size_t &rawLenOut, Frame &fOut) {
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
      if (need < 11 || need > 34) return false;
    }
    if (n == need) break;
  }
  if (n != need) return false;
  if (crc8408(rawOut, n) != 0) return false;

  rawLenOut = n;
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
  return true;
}

#if defined(ESP_PLATFORM)

bool aes128EncryptBlock(const uint8_t in[16], const uint8_t key[16], uint8_t out[16]) {
  esp_aes_context ctx;
  esp_aes_init(&ctx);
  int rc = esp_aes_setkey(&ctx, key, 128);
  if (rc == 0) rc = esp_aes_crypt_ecb(&ctx, ESP_AES_ENCRYPT, in, out);
  esp_aes_free(&ctx);
  return rc == 0;
}

#else
// Portable AES-128 ECB (FIPS-197) used only for host unit tests
static const uint8_t AES_SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static inline uint8_t xtime(uint8_t x) {
  return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0x00));
}

bool aes128EncryptBlock(const uint8_t in[16], const uint8_t key[16], uint8_t out[16]) {
  uint8_t rk[176];
  memcpy(rk, key, 16);
  uint8_t rcon = 0x01;
  for (int i = 16; i < 176; i += 4) {
    uint8_t t[4] = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
    if (i % 16 == 0) {
      uint8_t u = t[0];
      t[0] = (uint8_t)(AES_SBOX[t[1]] ^ rcon);
      t[1] = AES_SBOX[t[2]];
      t[2] = AES_SBOX[t[3]];
      t[3] = AES_SBOX[u];
      rcon = xtime(rcon);
    }
    for (int j = 0; j < 4; j++) rk[i + j] = (uint8_t)(rk[i - 16 + j] ^ t[j]);
  }
  uint8_t s[16];
  for (int i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ rk[i]);
  for (int round = 1; round <= 10; round++) {
    for (int i = 0; i < 16; i++) s[i] = AES_SBOX[s[i]];
    uint8_t t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
    if (round < 10) {
      for (int c = 0; c < 4; c++) {
        uint8_t *p = s + c * 4;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
        p[0] ^= (uint8_t)(xr ^ xtime((uint8_t)(a0 ^ a1)));
        p[1] ^= (uint8_t)(xr ^ xtime((uint8_t)(a1 ^ a2)));
        p[2] ^= (uint8_t)(xr ^ xtime((uint8_t)(a2 ^ a3)));
        p[3] ^= (uint8_t)(xr ^ xtime((uint8_t)(a3 ^ a0)));
      }
    }
    for (int i = 0; i < 16; i++) s[i] ^= rk[round * 16 + i];
  }
  memcpy(out, s, 16);
  return true;
}
#endif

bool create2WHmac(const uint8_t *transcript, size_t len, const uint8_t challenge[6],
                  const uint8_t systemKey[16], uint8_t outMac[6]) {
  uint8_t iv[16], enc[16];
  constructIv2W(transcript, len, challenge, iv);
  if (!aes128EncryptBlock(iv, systemKey, enc)) return false;
  memcpy(outMac, enc, 6);
  return true;
}

bool cryptKey2W(const uint8_t *ivData, size_t ivDataLen, const uint8_t challenge[6],
                const uint8_t inKey[16], uint8_t outKey[16]) {
  uint8_t iv[16], enc[16];
  constructIv2W(ivData, ivDataLen, challenge, iv);
  if (!aes128EncryptBlock(iv, TRANSFER_KEY, enc)) return false;
  for (int i = 0; i < 16; i++) outKey[i] = (uint8_t)(inKey[i] ^ enc[i]);
  return true;
}

bool cryptoSelfTest() {
  const uint8_t ch[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
  const uint8_t stackKey[16] = {
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
      0x09, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16
  };
  const uint8_t cmd31[1] = {0x31};
  const uint8_t expIv[16] = {
      0x31, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
      0x00, 0x62, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC
  };
  uint8_t iv[16];
  constructIv2W(cmd31, 1, ch, iv);
  if (memcmp(iv, expIv, 16) != 0) return false;

  const uint8_t encPush[16] = {
      0x10, 0x2E, 0x49, 0xA1, 0x6D, 0x3B, 0x69, 0x72,
      0x6F, 0x31, 0x92, 0xCF, 0x17, 0x53, 0x4A, 0xD9
  };
  uint8_t decKey[16];
  if (!cryptKey2W(cmd31, 1, ch, encPush, decKey)) return false;
  if (memcmp(decKey, stackKey, 16) != 0) return false;

  const uint8_t cmd36[1] = {0x36};
  const uint8_t expMac[6] = {0xC7, 0xFD, 0xC0, 0x66, 0x88, 0x18};
  uint8_t mac[6];
  if (!create2WHmac(cmd36, 1, ch, stackKey, mac)) return false;
  if (memcmp(mac, expMac, 6) != 0) return false;
  return true;
}

}  // namespace iohc
