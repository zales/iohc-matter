// Portable protocol, scheduling and bridge simulations. No physical radio or Matter stack.
// Run: clang++ -std=c++17 -Wall -Wextra -Werror -Isrc test/test_core.cpp src/iohc_crypto.cpp src/iohc_frame.cpp -o /tmp/test_iohc && /tmp/test_iohc

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "iohc_codec.h"
#include "iohc_crypto.h"
#include "iohc_frame.h"
#include "iohc_jobs.h"
#include "ota_gate.h"
#include "pairing_candidates.h"
#include "prg_button.h"
#include "radio_driver.h"
#include "radio_startup.h"
#include "reachability.h"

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
  EXPECT_TRUE(iohc::decodeAirFrame(air, airLen, rawDec, sizeof(rawDec), rawDecLen, rx));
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
  EXPECT_TRUE(!iohc::decodeAirFrame(badAir, badAirLen, rawDec, sizeof(rawDec), rawDecLen, rx));
  EXPECT_EQ(rawDecLen, 0u);

  // 3. Invalid UART framing (start bit != 0) must be rejected
  uint8_t brokenAir[64];
  std::memcpy(brokenAir, air, airLen);
  brokenAir[0] |= 0x80;
  EXPECT_TRUE(!iohc::decodeAirFrame(brokenAir, airLen, rawDec, sizeof(rawDec), rawDecLen, rx));
  EXPECT_TRUE(!iohc::decodeAirFrame(air, airLen, rawDec, rawLen - 1, rawDecLen, rx));
  EXPECT_TRUE(!iohc::decodeAirFrame(air, airLen - 2, rawDec, sizeof(rawDec), rawDecLen, rx));

  // 4. Oversized payload rejected by serializeFrame
  iohc::Frame huge{};
  huge.dataLen = 24;  // bodyLen = 1+3+3+1+24 = 32 > 31
  EXPECT_EQ(iohc::serializeFrame(huge, raw, sizeof(raw)), 0u);
  huge.dataLen = UINT8_MAX;
  EXPECT_EQ(iohc::serializeFrame(huge, raw, sizeof(raw)), 0u);
  EXPECT_EQ(iohc::encodeAirBits(raw, SIZE_MAX, air, sizeof(air)), 0u);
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
  EXPECT_EQ(ps.state, iohc_codec::MotorState::Moving);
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
  EXPECT_EQ(ps.state, iohc_codec::MotorState::Idle);
  EXPECT_EQ(ps.pos, 0);
  EXPECT_EQ(ps.targetPos, 0);
  EXPECT_EQ(ps.tilt, 25);
  EXPECT_EQ(ps.targetTilt, 25);

  for (int type : {1, 17, 18}) EXPECT_TRUE(iohc_codec::isTiltDevType(type));
  for (int type : {2, 3, 10, 16, 19}) {
    EXPECT_TRUE(iohc_codec::isCoverDevType(type));
    EXPECT_TRUE(!iohc_codec::isTiltDevType(type));
  }
  for (int type : {0, 4, 5, 6, 7, 13, 15, 20, 1023}) {
    EXPECT_TRUE(!iohc_codec::isCoverDevType(type));
    EXPECT_TRUE(!iohc_codec::isTiltDevType(type));
  }
}

static void testTiltExchange() {
  using namespace iohc_rf;
  // Anonymized measurements: laberning/home_io_control@c59b9c2, tests/corpus/captures/
  // exchange/tilt_cover_exchange_ack_echoes_precommand_tilt, statuspoll/tilt_cover_statuspoll_reports_settled_tilt_{before,after}.
  const uint8_t before[] = {5,0,0xc8,0,0xc8,0,0,0, 0,0,0,0, 0x20,0xc8,0,0};
  const uint8_t ack[] = {4,0x80,0xc8,0,0x20,0xc8,0,0};
  const uint8_t after[] = {5,0,0xc8,0,0xc8,0,0,0, 0,0,0,0, 0x20,0x37,0x2c,0};
  const uint32_t now = UINT32_MAX - 1000;
  BlindInfo b{};
  markOffline(b);
  iohc_codec::ParsedStatus ps{};
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, before, sizeof(before), ps));
  acceptStatus(b, ps, -62, now - 500);
  EXPECT_EQ(b.pos, 0);
  EXPECT_EQ(b.tilt, 0);
  recordCommand(b, JobType::SET_TILT, 75, ack, sizeof(ack), now);
  EXPECT_EQ(b.pos, 0);  // The selector and old angle would decode as 84% lift.
  EXPECT_EQ(b.targetPos, 0);
  EXPECT_EQ(b.tilt, 0);
  EXPECT_EQ(b.targetTilt, 75);
  EXPECT_EQ(b.state, MotorState::Moving);
  const uint32_t due = b.nextPollMs;
  EXPECT_EQ(due, (now + 2000U) | 1U);
  acceptStatus(b, ps, -62, now + 200, true);
  EXPECT_EQ(b.nextPollMs, due);
  EXPECT_EQ(b.targetTilt, 75);
  EXPECT_EQ(takeDuePoll(&b, 1, due), 0);
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, after, sizeof(after), ps));
  acceptStatus(b, ps, -61, due);
  EXPECT_EQ(b.pos, 0);
  EXPECT_EQ(b.tilt, 72);
  EXPECT_EQ(b.targetTilt, 72);
  EXPECT_TRUE(!b.nextPollMs && b.state == MotorState::Idle);
  for (auto action : {JobType::OPEN, JobType::CLOSE, JobType::SET_POS, JobType::STOP, JobType::SET_TILT}) {
    recordCommand(b, action, 30, nullptr, 0, now);
    EXPECT_TRUE(b.nextPollMs && b.pos == 0 && b.tilt == 72);
    EXPECT_EQ(b.lastSeenMs, due);
    b.nextPollMs = 0;
  }
}

static void testProfilesAndPolling() {
  using namespace iohc_rf;
  using iohc_store::CoverKind;
  // Version 1 raw bytes, including an existing custom short name.
  uint8_t bytes[50] = {1,2,3,2,'T','e','s','t'};
  bytes[36] = 'T';
  iohc_store::DeviceEntry entry{};
  memcpy(&entry, bytes, sizeof(entry));
  EXPECT_EQ(entry.kind(), CoverKind::EXTERIOR_SHADE);
  EXPECT_TRUE(!entry.lowPower());
  entry.setProfile(CoverKind::CURTAIN_TRACK, true);
  memcpy(bytes, &entry, sizeof(entry));
  iohc_store::DeviceEntry restored{};
  memcpy(&restored, bytes, sizeof(restored));
  EXPECT_TRUE(restored.lowPower() && restored.kind() == CoverKind::CURTAIN_TRACK);
  EXPECT_TRUE(!strcmp(restored.label,"Test") && !strcmp(restored.shortName,"T") && restored.dst[2] == 3);
  EXPECT_EQ(phy::startBits(true) * 1000U / phy::BITRATE_BPS, 510U);
  EXPECT_EQ(phy::startBits(false), 400U);

  iohc::Frame f{};
  f.dataLen = 9;
  f.data[0] = 4;
  f.data[5] = 2;
  f.data[6] = 0xcc;  // Somfy paired horizontal awning, type 16, always listening.
  const auto awning = discoveryInfo(f, -60);
  EXPECT_TRUE(!awning.hasTilt && !awning.lowPower);
  EXPECT_EQ(discoveredKind(awning), CoverKind::HORIZONTAL_AWNING);
  f.data[6] = 0xcd;
  EXPECT_TRUE(discoveryInfo(f, -60).lowPower);
  f.dataLen = 7;
  EXPECT_TRUE(!discoveryInfo(f, -60).lowPower);
  f.data[1] = 0xc0;
  EXPECT_EQ(discoveredKind(discoveryInfo(f, -60)), CoverKind::CURTAIN_TRACK);
  f.data[0] = 0;
  EXPECT_EQ(discoveredKind(discoveryInfo(f, -60)), CoverKind::EXTERIOR_SHADE);
  f.data[1] = 0x80;
  auto shutter = discoveryInfo(f, -60);
  EXPECT_EQ(discoveredKind(shutter), CoverKind::ROLLER_LIFT);
  shutter.hasTilt = true;
  EXPECT_EQ(discoveredKind(shutter), CoverKind::VENETIAN_TILT);

  BlindInfo b{};
  b.kind = (uint8_t)discoveredKind(awning);
  b.lowPower = true;
  const uint32_t now = UINT32_MAX - 60000;
  const uint8_t status[] = {4,0x60,0xc8,0,0x32,0,0,12};
  iohc_codec::ParsedStatus ps{};
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, status, sizeof(status), ps));
  acceptStatus(b, ps, -60, now);
  EXPECT_EQ(b.battery, 3);
  EXPECT_EQ(b.pos, 25);
  EXPECT_EQ(b.targetPos, 100);
  EXPECT_EQ(liftPercent(b.kind, b.pos), 75);
  EXPECT_EQ(liftPercent(b.kind, -1), -1);
  EXPECT_EQ(b.nextPollMs - now, 14000U);
  acceptStatus(b, ps, -60, now + 14000);
  EXPECT_EQ(b.nextPollMs - now, 22000U);
  ps.state = MotorState::Idle;
  acceptStatus(b, ps, -60, now);
  BackgroundPoller poller;
  EXPECT_EQ(poller.next(&b, 1, now + 180000), -1);
  EXPECT_EQ(poller.next(&b, 1, now + 1770000), -1);
  EXPECT_EQ(poller.next(&b, 1, now + 1800000), 0);
  uint32_t t = now + 1800000;
  for (uint32_t delay : {10000U, 20000U}) {
    EXPECT_TRUE(!failedPoll(b, t));
    EXPECT_EQ(b.nextPollMs - t, delay);
    t = b.nextPollMs;
    EXPECT_EQ(takeDuePoll(&b, 1, t), 0);
  }
  EXPECT_TRUE(failedPoll(b, t) && !b.seen && !b.battery && b.lowPower);
  EXPECT_TRUE(!failedPoll(b, t) && !b.seen && b.nextPollMs);
  EXPECT_EQ(takeDuePoll(&b, 1, t + 10000), 0);
  acceptStatus(b, ps, -62, t + 10000);
  EXPECT_TRUE(b.seen && !b.pollFailures && !b.nextPollMs);
}

static void testDiscoveryRetries() {
  using namespace iohc_rf;
  EXPECT_EQ(pairingReady(false, true, false, 0), PairResult::Unavailable);
  EXPECT_EQ(pairingReady(true, false, false, 0), PairResult::NoKey);
  EXPECT_EQ(pairingReady(true, true, true, 0), PairResult::Busy);
  EXPECT_EQ(pairingReady(true, true, false, MAX_BLINDS), PairResult::Full);
  EXPECT_EQ(pairingReady(true, true, false, MAX_BLINDS - 1), PairResult::Ok);
  unsigned elapsed = 0;
  auto late = confirmDiscovery([&](bool hop, uint32_t timeout) {
    elapsed += timeout;
    return hop && timeout >= 1353 ? PairResult::Ok : PairResult::NotFound;
  });
  EXPECT_EQ(late, PairResult::Ok);
  EXPECT_EQ(elapsed, 3000U);
  for (auto response : {PairResult::NotFound, PairResult::Refused, PairResult::Unavailable}) {
    unsigned attempts = 0;
    auto result = confirmDiscovery([&](bool, uint32_t) { ++attempts; return response; });
    EXPECT_EQ(result, response);
    EXPECT_EQ(attempts, response == PairResult::NotFound ? 3U : 1U);
  }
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
  b.state = MotorState::Moving;
  b.seen = true;
  b.pos = 50;
  b.targetPos = 100;
  b.lastSeenMs = UINT32_MAX - 4000;
  EXPECT_TRUE(!failedPoll(b, UINT32_MAX - 1000));
  EXPECT_TRUE(b.state == MotorState::Moving && b.nextPollMs > 0 && b.nextPollMs < 5000);
  uint32_t due = b.nextPollMs;
  EXPECT_EQ(takeDuePoll(&b, 1, due - 1), -1);
  EXPECT_EQ(takeDuePoll(&b, 1, due), 0);
  EXPECT_TRUE(!failedPoll(b, due));
  EXPECT_EQ(b.nextPollMs - due, 5000u);
  EXPECT_TRUE(failedPoll(b, b.nextPollMs));
  EXPECT_TRUE(!b.seen && b.state != MotorState::Moving && !b.nextPollMs && b.pos == -1 && b.targetPos == -1);

  b.state = MotorState::Moving;
  b.pollFailures = 0;
  b.seen = true;
  EXPECT_TRUE(!expireMotion(b, b.lastSeenMs + 74000));
  EXPECT_TRUE(expireMotion(b, b.lastSeenMs + 75000));
  EXPECT_TRUE(!expireMotion(b, b.lastSeenMs + 76000));
}

static void testRadioStartup() {
  using namespace iohc_rf;
  static int attempts, starts;
  auto init = [] { return ++attempts == 2; };
  auto start = [] { return ++starts == 2; };
  RadioStartup boot;
  uint32_t t = UINT32_MAX - 4999;
  EXPECT_TRUE(!boot.service(t, false, init, start));
  EXPECT_TRUE(!boot.service(t + 4999, true, init, start));
  EXPECT_EQ(attempts, 1);
  EXPECT_EQ(starts, 0);
  EXPECT_TRUE(!boot.service(t + 5000, false, init, start));
  EXPECT_EQ(attempts, 2);
  EXPECT_EQ(starts, 0);
  EXPECT_TRUE(!boot.service(t + 5001, true, init, start));
  EXPECT_TRUE(!boot.service(t + 10000, true, init, start));
  EXPECT_EQ(starts, 1);
  EXPECT_TRUE(boot.service(t + 10001, true, init, start));
  EXPECT_TRUE(boot.service(t + 20000, true, init, start));
  EXPECT_EQ(starts, 2);
  EXPECT_EQ(attempts, 2);

  JobQueue q;
  EXPECT_TRUE(q.push({0, JobType::OPEN, 0}));
  EXPECT_TRUE(q.push({1, JobType::STOP, 0}));
  q.discardPendingMoves();
  RfJob next{};
  EXPECT_TRUE(q.pop(next) && next.type == JobType::STOP && next.blindIdx == 1);
  EXPECT_TRUE(!q.pop(next));
}

static void testBridgeContact() {
  using namespace iohc_rf;
  BlindInfo b{};
  markOffline(b);
  Reachability endpoint;
  unsigned writes = 0;
  bool reachable = false;
  auto write = [&](bool value) {
    if (++writes == 1) return false;
    reachable = value;
    return true;
  };
  uint32_t now = UINT32_MAX - 3000;
  endpoint.sync(b.seen, now, write);
  EXPECT_EQ(writes, 0u);
  EXPECT_TRUE(!failedPoll(b, now));

  const uint8_t reply[] = {5, 0, 0x64, 0, 0x64, 0};
  iohc_codec::ParsedStatus status{};
  EXPECT_TRUE(!iohc_codec::parseStatusPayload(0x04, reply, 5, status));
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, reply, sizeof(reply), status));
  acceptStatus(b, status, -63, now);
  EXPECT_TRUE(b.seen && b.pos == 50 && b.state == MotorState::Idle);
  endpoint.sync(b.seen, now, write);
  EXPECT_TRUE(!reachable && !endpoint.retryDue(now + 4999));
  now += 5001;
  EXPECT_TRUE(endpoint.retryDue(now));
  endpoint.sync(b.seen, now, write);
  EXPECT_TRUE(reachable && !endpoint.retryDue(now));

  BackgroundPoller background;
  EXPECT_EQ(background.next(&b, 1, now + 140000), -1);
  now += 180000;
  EXPECT_EQ(background.next(&b, 1, now), 0);
  for (int i = 1; i <= 3; ++i) {
    if (i > 1) {
      now = b.nextPollMs;
      EXPECT_EQ(takeDuePoll(&b, 1, now), 0);
    }
    b.lastPollMs = now;
    EXPECT_EQ(failedPoll(b, now), i == 3);
    endpoint.sync(b.seen, now, write);
    EXPECT_EQ(reachable, i != 3);
  }
  EXPECT_TRUE(b.pos == -1 && b.targetPos == -1 && !b.nextPollMs);
  EXPECT_TRUE(!failedPoll(b, now));
  endpoint.sync(b.seen, now, write);
  EXPECT_EQ(writes, 3u);
  EXPECT_EQ(background.next(&b, 1, now + 30000), -1);
  EXPECT_EQ(background.next(&b, 1, now + 180000), 0);
  acceptStatus(b, status, -61, now + 180000);
  endpoint.sync(b.seen, now + 180000, write);
  EXPECT_TRUE(reachable && b.pollFailures == 0 && b.pos == 50);
  EXPECT_EQ(writes, 4u);

  uint8_t unknown[] = {0x27, 0, 0, 0, 0, 0};
  EXPECT_TRUE(iohc_codec::parseStatusPayload(0x04, unknown, sizeof(unknown), status));
  acceptStatus(b, status, -61, now);
  EXPECT_TRUE(b.seen && !b.nextPollMs && static_cast<uint8_t>(b.state) == 0x27);
  status.state = MotorState::Moving;
  status.remS = 10;
  acceptStatus(b, status, -61, now);
  EXPECT_EQ(b.nextPollMs, (now + 12000u) | 1u);
  EXPECT_EQ(background.next(&b, 1, now + 240000), -1);
}

static void testLongRunningPolls() {
  using namespace iohc_rf;
  BlindInfo motors[MAX_BLINDS]{};
  BackgroundPoller poller;
  unsigned polls[MAX_BLINDS]{};
  unsigned losses = 0, recoveries = 0;
  uint32_t now = 0;
  bool fair = true;
  // 120 simulated days, two millis() wraps, one intermittently silent motor.
  for (unsigned step = 1; step <= 120 * 24 * 120; ++step) {
    now += 30000;
    int idx = poller.next(motors, MAX_BLINDS, now);
    if (idx < 0 || idx >= MAX_BLINDS) {
      fair = false;
      break;
    }
    auto &b = motors[idx];
    if (polls[idx] && now - b.lastPollMs > 510000u) fair = false;
    ++polls[idx];
    b.lastPollMs = now;
    if (idx == 2 && polls[idx] % 10 == 0) {
      for (uint32_t dt : {0u, 5001u, 10001u}) {
        if (dt && takeDuePoll(motors, MAX_BLINDS, now + dt) != idx) fair = false;
        if (failedPoll(b, now + dt)) ++losses;
      }
    } else {
      if (!b.seen && polls[idx] > 1) ++recoveries;
      acceptStatus(b, iohc_codec::ParsedStatus{}, -60, now);
    }
  }
  EXPECT_TRUE(fair);
  for (auto n : polls) EXPECT_EQ(n, 21600u);
  EXPECT_EQ(losses, 2160u);
  EXPECT_EQ(recoveries, losses - 1);
}

static void testOtaCoordination() {
  tm local{};
  local.tm_year = 126;
  local.tm_mon = 11;
  local.tm_mday = 31;
  local.tm_hour = 1;
  local.tm_min = 2;
  local.tm_sec = 58;
  EXPECT_EQ(nightlyOtaDay(local, 179, 0), 0u);
  ++local.tm_sec;
  EXPECT_EQ(nightlyOtaDay(local, 179, 0), 20261231u);
  EXPECT_EQ(nightlyOtaDay(local, 179, 20261231), 0u);
  local.tm_min = 10;
  EXPECT_EQ(nightlyOtaDay(local, 0, 0), 0u);
  local.tm_hour = 2;
  local.tm_min = 0;
  EXPECT_EQ(nightlyOtaDay(local, 0, 0), 0u);

  OtaGate gate;
  using Owner = OtaGate::Owner;
  EXPECT_TRUE(gate.acquire(Owner::Matter));
  EXPECT_TRUE(!gate.acquire(Owner::Restart));
  gate.release(Owner::Restart);
  EXPECT_TRUE(gate.matterActive() && !gate.acquire(Owner::Matter));
  gate.release(Owner::Matter);
  EXPECT_TRUE(gate.acquire(Owner::Restart));
  gate.release(Owner::Matter);
  EXPECT_TRUE(!gate.acquire(Owner::Matter));
  gate.release(Owner::Restart);
  EXPECT_TRUE(gate.acquire(Owner::Matter));
}

static void testPairingCandidates() {
  using namespace iohc_rf;
  PairingCandidates scan;
  DiscoveredDevice results[MAX_BLINDS]{}, selected{};
  const uint8_t bridge[] = {0x41, 0x10, 0x01};
  iohc::Frame f{};
  f.cmd = 0x29;
  f.dataLen = 7;
  f.data[0] = 0x04;
  f.data[1] = 0x41;
  f.data[5] = 2;
  memcpy(f.dst, bridge, 3);
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  memcpy(f.src, bridge, 3);
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  f.src[0] = 0x57;
  f.dst[1]++;
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  f.dst[1]--;
  f.dataLen = 6;
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  f.dataLen = 7;
  EXPECT_TRUE(PairingCandidates::isReplyFor(f, bridge));
  f.ctrl0 = 0x20;
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  f.ctrl0 = 0;
  f.cmd = 0x2b;
  EXPECT_TRUE(!PairingCandidates::isReplyFor(f, bridge));
  EXPECT_TRUE(PairingCandidates::isReplyFor(f, bridge, 0x2b));
  f.cmd = 0x29;

  auto first = discoveryInfo(f, -56);
  EXPECT_EQ(first.devType, 17);
  EXPECT_TRUE(first.hasTilt);
  EXPECT_EQ(first.subType, 1);
  scan.add(first);
  scan.add(discoveryInfo(f, -70));
  auto other = first;
  other.dst[2]++;
  other.devType = 7;  // Gate opener, not a covering.
  scan.add(other);
  EXPECT_EQ(scan.finish(10, results), 1);
  EXPECT_TRUE(!scan.take(other.dst, 11, selected));
  other.devType = 2;
  scan.add(other);
  EXPECT_EQ(scan.finish(UINT32_MAX - 99, results), 2);
  EXPECT_TRUE(scan.take(other.dst, 59899, selected));
  EXPECT_TRUE(!PairingCandidates::matches(selected, first));
  EXPECT_TRUE(!scan.take(first.dst, 59899, selected));
  other.rssi = -75;
  EXPECT_TRUE(PairingCandidates::matches(selected, other));
  other.mfr++;
  EXPECT_TRUE(!PairingCandidates::matches(selected, other));
  other.mfr--;
  other.subType++;
  EXPECT_TRUE(!PairingCandidates::matches(selected, other));

  scan.add(first);
  scan.finish(UINT32_MAX - 99, results);
  EXPECT_TRUE(!scan.take(first.dst, 59900, selected));
  for (int i = 0; i <= MAX_BLINDS; ++i) {
    first.dst[2] = i;
    scan.add(first);
  }
  EXPECT_EQ(scan.finish(20, results), MAX_BLINDS);
  EXPECT_TRUE(!scan.take(first.dst, 21, selected));
  scan.clear();
  EXPECT_TRUE(!scan.take(results[0].dst, 22, selected));
}

static void testPrg() {
  heltec_ui::PrgButton button;
  using Event = heltec_ui::PrgButton::Event;
  button.update(true, false, UINT32_MAX - 100);
  button.update(false, false, UINT32_MAX - 50);
  EXPECT_EQ(button.update(false, false, 328), Event::None);
  EXPECT_EQ(button.update(false, false, 329), Event::Single);
  button.update(true, false, 500);
  button.update(false, false, 550);
  button.update(true, false, 650);
  EXPECT_EQ(button.update(false, false, 700), Event::Double);
  EXPECT_EQ(button.update(false, false, 1200), Event::None);
  button.update(true, false, 2000);
  EXPECT_EQ(button.update(true, false, 4200), Event::SetupHint);
  EXPECT_EQ(button.update(false, false, 4300), Event::Setup);
  button.update(true, false, 5000);
  EXPECT_EQ(button.update(true, false, 11000), Event::Decommission);
  EXPECT_EQ(button.update(true, false, 11500), Event::None);
  EXPECT_EQ(button.update(false, false, 12000), Event::None);
  button.update(true, true, 13000);
  EXPECT_EQ(button.update(true, true, 20000), Event::None);
  EXPECT_EQ(button.update(false, true, 21000), Event::None);
}

int main() {
  testCryptoAndFraming();
  testUtf8AndShortName();
  testHexAndJson();
  testSomfyWireAndStatus();
  testTiltExchange();
  testProfilesAndPolling();
  testDiscoveryRetries();
  testOtaManifestParser();
  testSceneQueue();
  testMotionRecovery();
  testRadioStartup();
  testBridgeContact();
  testLongRunningPolls();
  testOtaCoordination();
  testPairingCandidates();
  testPrg();
  std::printf("Unit tests finished: %d passed, %d failed\n", g_passed, g_failed);
  return (g_failed == 0) ? 0 : 1;
}
