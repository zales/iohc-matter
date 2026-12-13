#pragma once
// Pure, portable, zero-heap C++17 utilities for iohc-matter:
//   - UTF-8 safe copy & Czech ASCII transliteration for bitmap E-Ink fonts
//   - Hex encoding/decoding and JSON string escaping into fixed buffers
//   - Somfy io-homecontrol position/tilt wire conversion and 0x04/0x71 payload parser
// Has zero Arduino/ESP-IDF dependencies so it can be unit-tested directly on host.

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

namespace iohc_codec {

// Transliterate common Czech/Central-European UTF-8 chars to clean ASCII for bitmap E-Ink fonts.
static inline void utf8ToAscii(const char *src, char *dst, size_t dstSize) {
  if (!dst || dstSize == 0) return;
  size_t o = 0;
  for (size_t i = 0; src && src[i] && o + 1 < dstSize; ) {
    uint8_t c = (uint8_t)src[i];
    if (c < 0x80) {
      dst[o++] = (c >= 0x20 && c < 0x7F) ? (char)c : ' ';
      i++;
      continue;
    }
    if ((c & 0xE0) == 0xC0 && src[i + 1]) {
      uint16_t cp = (uint16_t)(((uint16_t)(c & 0x1F) << 6) | ((uint8_t)src[i + 1] & 0x3F));
      i += 2;
      char rep = 0;
      switch (cp) {
        case 0x00C1: case 0x00C4: rep = 'A'; break;
        case 0x00E1: case 0x00E4: rep = 'a'; break;
        case 0x010C: rep = 'C'; break;
        case 0x010D: rep = 'c'; break;
        case 0x010E: rep = 'D'; break;
        case 0x010F: rep = 'd'; break;
        case 0x00C9: case 0x011A: rep = 'E'; break;
        case 0x00E9: case 0x011B: rep = 'e'; break;
        case 0x00CD: rep = 'I'; break;
        case 0x00ED: rep = 'i'; break;
        case 0x0139: case 0x013D: rep = 'L'; break;
        case 0x013A: case 0x013E: rep = 'l'; break;
        case 0x0147: rep = 'N'; break;
        case 0x0148: rep = 'n'; break;
        case 0x00D3: case 0x00D6: rep = 'O'; break;
        case 0x00F3: case 0x00F6: rep = 'o'; break;
        case 0x0158: rep = 'R'; break;
        case 0x0159: rep = 'r'; break;
        case 0x0160: rep = 'S'; break;
        case 0x0161: rep = 's'; break;
        case 0x0164: rep = 'T'; break;
        case 0x0165: rep = 't'; break;
        case 0x00DA: case 0x016E: case 0x00DC: rep = 'U'; break;
        case 0x00FA: case 0x016F: case 0x00FC: rep = 'u'; break;
        case 0x00DD: rep = 'Y'; break;
        case 0x00FD: rep = 'y'; break;
        case 0x017D: rep = 'Z'; break;
        case 0x017E: rep = 'z'; break;
        default: break;
      }
      if (rep) dst[o++] = rep;
      continue;
    }
    // Skip 3/4-byte UTF-8 sequences safely without reading past null terminator
    size_t skip = ((c & 0xF0) == 0xE0) ? 3 : (((c & 0xF8) == 0xF0) ? 4 : 1);
    while (skip-- && src[i]) i++;
  }
  dst[o] = '\0';
}

// Copy UTF-8 string into fixed buffer without splitting a multi-byte character at the boundary.
static inline void copyUtf8Safe(char *dst, size_t dstSize, const char *src) {
  if (!dst || dstSize == 0) return;
  if (!src) { dst[0] = '\0'; return; }
  size_t len = strlen(src);
  if (len >= dstSize) {
    len = dstSize - 1;
    // Step back over any trailing continuation bytes (10xxxxxx)
    while (len > 0 && ((uint8_t)src[len] & 0xC0) == 0x80) len--;
    // If src[len] was the start of a multi-byte sequence truncated before its end, len already excludes it
  }
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static inline bool asciiPrefixMatch(const char *s, const char *prefix, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char a = s[i];
    char b = prefix[i];
    if (!a) return false;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

// Derive a compact E-Ink shortName from UTF-8 label (strip leading "Zaluzie " only if remainder is a room name).
static inline void makeShortName(const char *label, char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  char ascii[40];
  utf8ToAscii(label, ascii, sizeof(ascii));
  const char *p = ascii;
  while (*p == ' ') p++;
  const char *stripped = p;
  if (asciiPrefixMatch(p, "Blind ", 6)) stripped = p + 6;
  else if (asciiPrefixMatch(p, "Shutter ", 8)) stripped = p + 8;
  else if (asciiPrefixMatch(p, "Shade ", 6)) stripped = p + 6;
  else if (asciiPrefixMatch(p, "Awning ", 7)) stripped = p + 7;
  else if (asciiPrefixMatch(p, "Zaluzie ", 8)) stripped = p + 8;
  else if (asciiPrefixMatch(p, "Roleta ", 7)) stripped = p + 7;
  else if (asciiPrefixMatch(p, "Markyza ", 8)) stripped = p + 8;
  while (*stripped == ' ') stripped++;

  bool allDigits = (*stripped != '\0');
  for (const char *q = stripped; *q; q++) {
    if (*q < '0' || *q > '9') { allDigits = false; break; }
  }
  if (*stripped != '\0' && !allDigits && strlen(stripped) >= 3) {
    p = stripped;
  }

  size_t n = strlen(p);
  if (n >= outSize) n = outSize - 1;
  memcpy(out, p, n);
  out[n] = '\0';
  if (out[0] >= 'a' && out[0] <= 'z') out[0] = (char)(out[0] - 'a' + 'A');
}

// Format binary buffer as lowercase hex into fixed char buffer (returns out).
static inline const char *toHexBuf(const uint8_t *b, size_t n, char *out, size_t outSize) {
  if (!out || outSize == 0) return "";
  static const char HEXC[] = "0123456789abcdef";
  size_t maxBytes = (outSize - 1) / 2;
  size_t count = (n < maxBytes) ? n : maxBytes;
  for (size_t i = 0; i < count; i++) {
    out[i * 2] = HEXC[(b[i] >> 4) & 0xF];
    out[i * 2 + 1] = HEXC[b[i] & 0xF];
  }
  out[count * 2] = '\0';
  return out;
}

static inline bool parseHex(const char *s, uint8_t *out, size_t n) {
  if (!s || !out) return false;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < n; i++) {
    char hi = s[i * 2], lo = s[i * 2 + 1];
    if (!hi || !lo) return false;
    int h = nib(hi), l = nib(lo);
    if (h < 0 || l < 0) return false;
    out[i] = (uint8_t)((h << 4) | l);
  }
  return s[n * 2] == '\0';
}

// Escape UTF-8 string for JSON into a fixed char buffer (never overflows, always NUL-terminated).
static inline const char *jsonEscapeBuf(const char *src, char *dst, size_t dstSize) {
  if (!dst || dstSize == 0) return "";
  size_t o = 0;
  for (; src && *src; src++) {
    char c = *src;
    if (c == '"' || c == '\\') {
      if (o + 2 >= dstSize) break;
      dst[o++] = '\\';
      dst[o++] = c;
    } else if (c == '\n') {
      if (o + 2 >= dstSize) break;
      dst[o++] = '\\';
      dst[o++] = 'n';
    } else if (c == '\r') {
      if (o + 2 >= dstSize) break;
      dst[o++] = '\\';
      dst[o++] = 'r';
    } else if (c == '\t') {
      if (o + 2 >= dstSize) break;
      dst[o++] = '\\';
      dst[o++] = 't';
    } else if ((uint8_t)c >= 0x20) {
      if (o + 1 >= dstSize) break;
      dst[o++] = c;
    }
  }
  dst[o] = '\0';
  return dst;
}

static inline int wireToOpenPct(uint16_t raw) {
  if (raw > 0xC800) return -1;
  int closurePct = (int)(((uint32_t)raw * 100u + 0x6400u) / 0xC800u);
  if (closurePct < 0) closurePct = 0;
  if (closurePct > 100) closurePct = 100;
  return 100 - closurePct;
}

static inline uint16_t openPctToWire(int openPct) {
  if (openPct < 0) openPct = 0;
  if (openPct > 100) openPct = 100;
  int closure = 100 - openPct;
  return (uint16_t)((closure * 0xC800u) / 100u);
}

static inline bool isTiltDevType(uint16_t devType) {
  return devType == 1 || devType == 17 || devType == 18;
}

static inline bool isCoverDevType(uint16_t type) {
  return isTiltDevType(type) || type == 2 || type == 3 || type == 10 || type == 16 || type == 19;
}

enum class MotorState : uint8_t { Moving = 4, Idle = 5, Offline = 0xff };

struct ParsedStatus {
  MotorState state = MotorState::Idle;
  int8_t pos = -1;
  int8_t targetPos = -1;
  int8_t tilt = -1;
  int8_t targetTilt = -1;
  int16_t remS = -1;
  uint8_t battery = 0;  // 0 not reported, 1 low, 2 normal, 3 full
};

// Decode Somfy io-homecontrol 0x04 (direct status reply) or 0x71 (broadcast status) payload.
static inline bool parseStatusPayload(uint8_t cmd, const uint8_t *d, uint8_t dlen, ParsedStatus &out) {
  out = ParsedStatus{};
  if (!d) return false;
  if (dlen) out.state = static_cast<MotorState>(d[0]);
  if (dlen >= 2) out.battery = (d[1] >> 5) & 3;

  if (cmd == 0x04 && dlen >= 6) {
    uint16_t mpTarget = (uint16_t)(((uint16_t)d[2] << 8) | d[3]);
    uint16_t mpCurr = (uint16_t)(((uint16_t)d[4] << 8) | d[5]);
    out.targetPos = (int8_t)wireToOpenPct(mpTarget);
    out.pos = (int8_t)wireToOpenPct(mpCurr);
    if (dlen >= 8) out.remS = (int16_t)(((uint16_t)d[6] << 8) | d[7]);
    if (dlen >= 15 && d[12] == 0x20) {
      uint16_t tiltRaw = (uint16_t)(((uint16_t)d[13] << 8) | d[14]);
      out.tilt = (int8_t)wireToOpenPct(tiltRaw);
    }
    return true;
  }
  if (cmd == 0x71 && dlen >= 9) {
    uint16_t mpTarget = (uint16_t)(((uint16_t)d[5] << 8) | d[6]);
    uint16_t mpCurr = (uint16_t)(((uint16_t)d[7] << 8) | d[8]);
    out.targetPos = (int8_t)wireToOpenPct(mpTarget);
    out.pos = (int8_t)wireToOpenPct(mpCurr);
    if (dlen >= 20 && d[15] == 0x03) {
      uint16_t tTarget = (uint16_t)(((uint16_t)d[16] << 8) | d[17]);
      uint16_t tCurr = (uint16_t)(((uint16_t)d[18] << 8) | d[19]);
      out.targetTilt = (int8_t)wireToOpenPct(tTarget);
      out.tilt = (int8_t)wireToOpenPct(tCurr);
      if (out.tilt < 0) out.tilt = out.targetTilt;
    }
    return true;
  }
  return false;
}

// ============================================================================
// HTTP/HTTPS OTA manifest.json zero-heap parser
// Expected JSON fields: "version" (uint32), "version_str" (string),
// "url" (http:// or https://), "sha256" (64 hex chars), optional "size" (uint32).
// ============================================================================
struct OtaManifest {
  uint32_t version = 0;
  uint32_t size = 0;
  char versionStr[32] = "";
  char url[192] = "";
  uint8_t sha256[32] = {0};
  bool hasSha256 = false;
};

static inline const char *findJsonValue(const char *json, const char *key) {
  if (!json || !key) return nullptr;
  char pat[40];
  int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
  if (n <= 0 || (size_t)n >= sizeof(pat)) return nullptr;
  const char *p = json;
  while ((p = strstr(p, pat)) != nullptr) {
    const char *q = p + n;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    if (*q == ':') {
      q++;
      while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
      return q;
    }
    p += n;
  }
  return nullptr;
}

static inline bool extractJsonUint32(const char *json, const char *key, uint32_t &out) {
  const char *v = findJsonValue(json, key);
  if (!v || *v < '0' || *v > '9') return false;
  uint64_t acc = 0;
  while (*v >= '0' && *v <= '9') {
    acc = acc * 10u + (uint64_t)(*v - '0');
    if (acc > 0xFFFFFFFFULL) return false;
    v++;
  }
  out = (uint32_t)acc;
  return true;
}

static inline bool extractJsonString(const char *json, const char *key, char *out, size_t outSize) {
  if (!out || outSize == 0) return false;
  out[0] = '\0';
  const char *v = findJsonValue(json, key);
  if (!v || *v != '"') return false;
  v++;
  size_t o = 0;
  while (*v && *v != '"') {
    char c = *v++;
    if (c == '\\') {
      if (!*v) return false;
      char esc = *v++;
      if (esc == '"' || esc == '\\' || esc == '/') c = esc;
      else if (esc == 'n') c = '\n';
      else if (esc == 'r') c = '\r';
      else if (esc == 't') c = '\t';
      else c = esc;
    }
    if (o + 1 >= outSize) return false;
    out[o++] = c;
  }
  if (*v != '"') return false;
  out[o] = '\0';
  return true;
}

static inline bool parseOtaManifest(const char *json, OtaManifest &out) {
  out = OtaManifest{};
  if (!json) return false;
  if (!extractJsonUint32(json, "version", out.version) || out.version == 0) return false;
  if (!extractJsonString(json, "url", out.url, sizeof(out.url))) return false;
  if (strncmp(out.url, "http://", 7) != 0 && strncmp(out.url, "https://", 8) != 0) return false;
  (void)extractJsonString(json, "version_str", out.versionStr, sizeof(out.versionStr));
  (void)extractJsonUint32(json, "size", out.size);
  char shaHex[72];
  if (extractJsonString(json, "sha256", shaHex, sizeof(shaHex))) {
    out.hasSha256 = parseHex(shaHex, out.sha256, 32);
  }
  return true;
}

}  // namespace iohc_codec
