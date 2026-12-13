// Host C++17 unit test suite for iohc-matter pure protocol, crypto, and codec modules.
// Run: clang++ -std=c++17 -Wall -Wextra -Werror -Isrc test/test_core.cpp src/iohc_crypto.cpp -o /tmp/test_iohc && /tmp/test_iohc

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "iohc_codec.h"
#include "iohc_crypto.h"
#include "iohc_jobs.h"

static int g_passed = 0;
static int g_failed = 0;

#define EXPECT_TRUE(cond) do { \
  if (cond) { g_passed++; } \
  else { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    g_failed++; \
  } \
} while (0)

#define EXPECT_EQ(a, b) do { \
  auto _va = (a); auto _vb = (b); \
  if (_va == _vb) { g_passed++; } \
  else { \
    std::fprintf(stderr, "FAIL %s:%d: %s (%ld) != %s (%ld)\n", __FILE__, __LINE__, \
                 #a, (long)_va, #b, (long)_vb); \
    g_failed++; \
  } \
} while (0)

#define EXPECT_STREQ(a, b) do { \
  const char *_sa = (a); const char *_sb = (b); \
  if (std::strcmp(_sa, _sb) == 0) { g_passed++; } \
  else { \
    std::fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _sa, _sb); \
    g_failed++; \
  } \
} while (0)

static void testCryptoAndFraming() {
  EXPECT_TRUE(iohc::cryptoSelfTest());

  // 1. Standard 2W frame round-trip: serialize -> air encode -> air decode
  iohc::Frame tx{};
  tx.ctrl0 = 0x40;
  tx.ctrl1 = 0x00;
  tx.dst[0] = 0x3B; tx.dst[1] = 0x56; tx.dst[2] = 0xC0;
  tx.src[0] = 0xEE; tx.src[1] = 0x94; tx.src[2] = 0x0B;
  tx.cmd = 0x00;
  const uint8_t payload[6] = {0x01, 0xE7, 0x64, 0x00, 0x00, 0x00};
  std::memcpy(tx.data, payload, sizeof(payload));
  tx.dataLen = sizeof(payload);

  uint8_t raw[36], air[64], rawDec[36];
  size_t rawLen = iohc::serializeFrame(tx, raw, sizeof(raw));
  EXPECT_EQ(rawLen, 17u);
  EXPECT_EQ(iohc::crc8408(raw, rawLen), 0u);

  size_t airLen = iohc::encodeAirBits(raw, rawLen, air, sizeof(air));
  EXPECT_TRUE(airLen > 0);

  iohc::Frame rx{};
  size_t rawDecLen = 0;
  EXPECT_TRUE(iohc::decodeAirFrame(air, airLen, rawDec, rawDecLen, rx));
  EXPECT_EQ(rawDecLen, rawLen);
  EXPECT_EQ(rx.cmd, 0x00);
  EXPECT_EQ(rx.dataLen, 6u);
  EXPECT_EQ(std::memcmp(rx.dst, tx.dst, 3), 0);
  EXPECT_EQ(std::memcmp(rx.src, tx.src, 3), 0);
  EXPECT_EQ(std::memcmp(rx.data, payload, 6), 0);

  // 2. Corrupted CRC must be rejected
  uint8_t badRaw[36];
  std::memcpy(badRaw, raw, rawLen);
  badRaw[10] ^= 0x01;
  uint8_t badAir[64];
  size_t badAirLen = iohc::encodeAirBits(badRaw, rawLen, badAir, sizeof(badAir));
  EXPECT_TRUE(!iohc::decodeAirFrame(badAir, badAirLen, rawDec, rawDecLen, rx));

  // 3. Invalid UART framing (start bit != 0) must be rejected
  uint8_t brokenAir[64];
  std::memcpy(brokenAir, air, airLen);
  brokenAir[0] |= 0x80;
  EXPECT_TRUE(!iohc::decodeAirFrame(brokenAir, airLen, rawDec, rawDecLen, rx));

  // 4. Oversized payload rejected by serializeFrame
  iohc::Frame huge{};
  huge.dataLen = 24;  // bodyLen = 1+3+3+1+24 = 32 > 31
  EXPECT_EQ(iohc::serializeFrame(huge, raw, sizeof(raw)), 0u);
}

static void testUtf8AndShortName() {
  char out[64];
  iohc_codec::utf8ToAscii("Žaluzie obývák dveře", out, sizeof(out));
  EXPECT_STREQ(out, "Zaluzie obyvak dvere");

  iohc_codec::utf8ToAscii("Příliš žluťoučký kůň úpěl ďábelské ódy", out, sizeof(out));
  EXPECT_STREQ(out, "Prilis zlutoucky kun upel dabelske ody");

  // Truncated 2-byte, 3-byte, and 4-byte UTF-8 sequences must never read OOB
  const char trunc2[] = {'A', (char)0xC5, '\0'};
  iohc_codec::utf8ToAscii(trunc2, out, sizeof(out));
  EXPECT_STREQ(out, "A");

  const char trunc3[] = {'B', (char)0xE2, (char)0x82, '\0'};
  iohc_codec::utf8ToAscii(trunc3, out, sizeof(out));
  EXPECT_STREQ(out, "B");

  const char trunc4[] = {'C', (char)0xF0, (char)0x9F, '\0'};
  iohc_codec::utf8ToAscii(trunc4, out, sizeof(out));
  EXPECT_STREQ(out, "C");

  // copyUtf8Safe must not cut a 2-byte UTF-8 sequence ('ž' = C5 BE) in half
  char smallBuf[5];  // max 4 bytes + NUL
  iohc_codec::copyUtf8Safe(smallBuf, sizeof(smallBuf), "abcž");  // bytes: a(0) b(1) c(2) C5(3) BE(4)
  EXPECT_STREQ(smallBuf, "abc");  // dropped partial C5 lead byte cleanly

  char exactBuf[6];
  iohc_codec::copyUtf8Safe(exactBuf, sizeof(exactBuf), "abcž");
  EXPECT_STREQ(exactBuf, "abcž");

  // makeShortName (English & Czech prefixes)
  char sn[14];
  iohc_codec::makeShortName("Blind Living Room", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Living Room");
  iohc_codec::makeShortName("Shutter Bedroom", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Bedroom");
  iohc_codec::makeShortName("Blind 1", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Blind 1");
  iohc_codec::makeShortName("Žaluzie obývák televize", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Obyvak televi");
  iohc_codec::makeShortName("Žaluzie kuchyň", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Kuchyn");
  iohc_codec::makeShortName("Žaluzie 1", sn, sizeof(sn));
  EXPECT_STREQ(sn, "Zaluzie 1");
}

static void testHexAndJson() {
  const uint8_t bytes[3] = {0xEE, 0x94, 0x0B};
  char hex[8];
  EXPECT_STREQ(iohc_codec::toHexBuf(bytes, 3, hex, sizeof(hex)), "ee940b");

  uint8_t parsed[3] = {0};
  EXPECT_TRUE(iohc_codec::parseHex("EE940b", parsed, 3));
  EXPECT_EQ(std::memcmp(parsed, bytes, 3), 0);
  EXPECT_TRUE(!iohc_codec::parseHex("ee940", parsed, 3));
  EXPECT_TRUE(!iohc_codec::parseHex("ee940b00", parsed, 3));
  EXPECT_TRUE(!iohc_codec::parseHex("ee94zz", parsed, 3));

  char jbuf[64];
  iohc_codec::jsonEscapeBuf("A\"B\\C\nD\tE\x01", jbuf, sizeof(jbuf));
  EXPECT_STREQ(jbuf, "A\\\"B\\\\C\\nD\\tE");

  // Truncation boundary safety on escape sequence
  char tiny[4];
  iohc_codec::jsonEscapeBuf("ab\"", tiny, sizeof(tiny));
  EXPECT_STREQ(tiny, "ab");
}

static void testSomfyWireAndStatus() {
  EXPECT_EQ(iohc_codec::wireToOpenPct(0x0000), 100);
  EXPECT_EQ(iohc_codec::wireToOpenPct(0x6400), 50);
  EXPECT_EQ(iohc_codec::wireToOpenPct(0xC800), 0);
  EXPECT_EQ(iohc_codec::wireToOpenPct(0xC801), -1);
  EXPECT_EQ(iohc_codec::wireToOpenPct(0xFFFF), -1);

  EXPECT_EQ(iohc_codec::openPctToWire(100), 0x0000);
  EXPECT_EQ(iohc_codec::openPctToWire(50), 0x6400);
  EXPECT_EQ(iohc_codec::openPctToWire(0), 0xC800);
  EXPECT_EQ(iohc_codec::openPctToWire(-10), 0xC800);
  EXPECT_EQ(iohc_codec::openPctToWire(150), 0x0000);

  // Real 0x04 reply: state=4 (moving), target=0x0000 (100% open), curr=0xC800 (0% open), remS=12, tilt=0x6400 (50%)
  const uint8_t d04[15] = {
      0x04, 0x00, 0x00, 0x00, 0xC8, 0x00, 0x00, 0x0C,
      0x00, 0x00, 0x00, 0x00, 0x20, 0x64, 0x00
  };
  iohc_codec::ParsedStatus ps{};
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, d04, sizeof(d04), ps));
  EXPECT_EQ(ps.state, 4);
  EXPECT_EQ(ps.targetPos, 100);
  EXPECT_EQ(ps.pos, 0);
  EXPECT_EQ(ps.remS, 12);
  EXPECT_EQ(ps.tilt, 50);

  // Real 0x71 broadcast: state=5 (idle), target=0xC800 (0%), curr=0xC800 (0%), tilt target=0x9600 (25%), curr=0x9600 (25%)
  const uint8_t d71[20] = {
      0x05, 0x00, 0x00, 0x00, 0x00,
      0xC8, 0x00, 0xC8, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x03, 0x96, 0x00, 0x96, 0x00
  };
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x71, d71, sizeof(d71), ps));
  EXPECT_EQ(ps.state, 5);
  EXPECT_EQ(ps.pos, 0);
  EXPECT_EQ(ps.targetPos, 0);
  EXPECT_EQ(ps.tilt, 25);
  EXPECT_EQ(ps.targetTilt, 25);

  EXPECT_TRUE(iohc_codec::isTiltDevType(2));
  EXPECT_TRUE(iohc_codec::isTiltDevType(16));
  EXPECT_TRUE(!iohc_codec::isTiltDevType(1));
}

static void testOtaManifestParser() {
  const char *validJson =
      "{\n"
      "  \"version\": 201,\n"
      "  \"version_str\": \"iohc-matter-2.0.1\",\n"
      "  \"url\": \"https://github.com/user/repo/releases/download/v2.0.1/firmware.bin\",\n"
      "  \"sha256\": \"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\n"
      "  \"size\": 2048000\n"
      "}";
  iohc_codec::OtaManifest m{};
  EXPECT_TRUE(iohc_codec::parseOtaManifest(validJson, m));
  EXPECT_EQ(m.version, 201u);
  EXPECT_EQ(m.size, 2048000u);
  EXPECT_STREQ(m.versionStr, "iohc-matter-2.0.1");
  EXPECT_STREQ(m.url, "https://github.com/user/repo/releases/download/v2.0.1/firmware.bin");
  EXPECT_TRUE(m.hasSha256);
  EXPECT_EQ(m.sha256[0], 0x01);
  EXPECT_EQ(m.sha256[31], 0xEF);

  // Reject non-http(s) URL
  const char *badScheme = "{\"version\":202,\"url\":\"ftp://evil.example/fw.bin\"}";
  EXPECT_TRUE(!iohc_codec::parseOtaManifest(badScheme, m));

  // Reject missing version / version 0
  const char *zeroVer = "{\"version\":0,\"url\":\"https://example.com/fw.bin\"}";
  EXPECT_TRUE(!iohc_codec::parseOtaManifest(zeroVer, m));

  // Bad sha256 length sets hasSha256 = false
  const char *shortSha = "{\"version\":202,\"url\":\"http://192.168.1.5/fw.bin\",\"sha256\":\"abcd\"}";
  EXPECT_TRUE(iohc_codec::parseOtaManifest(shortSha, m));
  EXPECT_TRUE(!m.hasSha256);
}

static void testSceneQueue() {
  using namespace iohc_rf;
  JobQueue q;
  BlindInfo blinds[MAX_BLINDS]{};
  RfJob job{};
  EXPECT_TRUE(q.scene("poll", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.scene("shade", blinds, MAX_BLINDS));
  EXPECT_TRUE(!q.push({0, JobType::OPEN, 100}));
  EXPECT_TRUE(!q.scene("invalid", blinds, 1));
  for (uint8_t i = 0; i < MAX_BLINDS; ++i) {
    EXPECT_TRUE(q.pop(job) && job.blindIdx == i && job.type == JobType::POLL);
  }
  for (uint8_t i = 0; i < MAX_BLINDS; ++i) {
    EXPECT_TRUE(q.pop(job) && job.blindIdx == i && job.type == JobType::CLOSE);
    EXPECT_TRUE(q.pop(job) && job.blindIdx == i && job.type == JobType::SET_TILT && job.value == 50);
  }
  EXPECT_TRUE(!q.pop(job));

  EXPECT_TRUE(q.scene("shade", blinds, MAX_BLINDS));
  EXPECT_TRUE(!q.scene("shade", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.scene("open", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.push({3, JobType::STOP, 0}));
  EXPECT_TRUE(q.push({3, JobType::STOP, 0}));
  EXPECT_TRUE(q.pop(job) && job.type == JobType::STOP && job.blindIdx == 3);
  int remaining = 0;
  while (q.pop(job)) {
    EXPECT_TRUE(job.blindIdx != 3);
    ++remaining;
  }
  EXPECT_EQ(remaining, 3 * (MAX_BLINDS - 1));

  EXPECT_TRUE(q.scene("open", blinds, 3));
  EXPECT_TRUE(q.push({2, JobType::STOP, 0}));
  q.removeBlind(0);
  EXPECT_TRUE(q.pop(job) && job.type == JobType::STOP && job.blindIdx == 1);
  EXPECT_TRUE(q.pop(job) && job.type == JobType::OPEN && job.blindIdx == 0);
  EXPECT_TRUE(!q.pop(job));

  EXPECT_TRUE(q.scene("shade", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.scene("close", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.scene("stop", blinds, MAX_BLINDS));
  EXPECT_TRUE(q.push({0, JobType::OPEN, 100}));
  for (uint8_t i = 0; i < MAX_BLINDS; ++i) {
    EXPECT_TRUE(q.pop(job) && job.type == JobType::STOP && job.blindIdx == i);
  }
  EXPECT_TRUE(q.pop(job) && job.type == JobType::OPEN && job.blindIdx == 0);
  EXPECT_TRUE(!q.pop(job));
}

static void testMotionRecovery() {
  using namespace iohc_rf;
  BlindInfo b{};
  b.state = 4;
  b.seen = true;
  b.pos = 50;
  b.targetPos = 100;
  b.lastSeenMs = UINT32_MAX - 4000;
  EXPECT_TRUE(!failedFollowUp(b, UINT32_MAX - 1000));
  EXPECT_TRUE(b.state == 4 && b.nextPollMs > 0 && b.nextPollMs < 5000);
  EXPECT_TRUE(!failedFollowUp(b, b.nextPollMs));
  EXPECT_TRUE(failedFollowUp(b, b.nextPollMs));
  EXPECT_TRUE(!b.seen && b.state != 4 && !b.nextPollMs && b.pos == -1 && b.targetPos == -1);

  b.state = 4;
  b.pollFailures = 0;
  b.seen = true;
  EXPECT_TRUE(!expireMotion(b, b.lastSeenMs + 74000));
  EXPECT_TRUE(expireMotion(b, b.lastSeenMs + 75000));
  EXPECT_TRUE(!expireMotion(b, b.lastSeenMs + 76000));
}

int main() {
  testCryptoAndFraming();
  testUtf8AndShortName();
  testHexAndJson();
  testSomfyWireAndStatus();
  testOtaManifestParser();
  testSceneQueue();
  testMotionRecovery();
  std::printf("Unit tests finished: %d passed, %d failed\n", g_passed, g_failed);
  return (g_failed == 0) ? 0 : 1;
}
