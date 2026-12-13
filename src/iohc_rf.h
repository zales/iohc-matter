#pragma once
// Somfy io-homecontrol 2W RF engine with dedicated FreeRTOS task, mutex-guarded SX1262 access,
// thread-safe job queue & state snapshots, and 2W onboarding primitives.

#include <stddef.h>
#include <stdint.h>
#include "iohc_store.h"
#include "iohc_codec.h"

namespace iohc_rf {

using iohc_codec::MotorState;
inline constexpr uint8_t MAX_BLINDS = iohc_store::MAX_DEVICES;
inline constexpr uint8_t MAX_SNIFFED = 16;

struct BlindInfo {
  uint8_t dst[3];
  char name[14];       // ASCII short name for E-Ink UI
  char label[32];      // Full UTF-8 label for Matter
  uint8_t kind;        // iohc_store::CoverKind
  int8_t pos;          // -1 = unknown, 0..100 (HA open %: 0=closed, 100=open)
  int8_t tilt;         // -1 = unknown, 0..100 (HA open %: 0=closed, 100=open)
  int8_t targetPos;    // -1 = unknown, 0..100
  int8_t targetTilt;   // -1 = unknown, 0..100
  MotorState state;
  uint8_t pollFailures;
  bool lowPower;
  uint8_t battery;
  uint8_t lastRemaining;
  float rssi;
  bool seen;
  uint32_t lastSeenMs;
  uint32_t lastPollMs;
  uint32_t nextPollMs;
};

struct DiscoveredDevice {
  uint8_t dst[3];
  uint16_t devType;
  uint8_t subType;
  uint8_t mfr;
  float rssi;
  bool hasTilt;
  bool fromPassive;
  bool lowPower;
  bool configWarning;
};

struct DiagStats {
  uint32_t txCount;
  uint32_t rxCount;
  uint32_t lastRfActivityMs;
  float lastRssi;
};

enum class JobType : uint8_t { OPEN, CLOSE, STOP, SET_POS, SET_TILT, POLL };

using StatusCallback = void (*)(uint8_t blindIdx);
using KeyExtractedCallback = void (*)();

// Lifecycle & callbacks
void setStatusCallback(StatusCallback cb);
void setKeyExtractedCallback(KeyExtractedCallback cb);
bool begin();
bool isReady();
bool startTask();  // Starts dedicated Core-1 FreeRTOS RF task (non-blocking loop!)

// Thread-safe command queue
bool enqueueJob(uint8_t blindIdx, JobType type, uint8_t value = 0);
bool enqueueSceneAll(const char *scene);

// Thread-safe configuration & state snapshots
bool hasKey();
bool generateRandomKeyAndSrc();
bool setKeyHex(const char *keyHex, const char *srcHex = nullptr);
void reloadFromStore();
bool saveDiscoveredDevices(const DiscoveredDevice *found, uint8_t count);

uint8_t getBlindCount();
bool getBlindSnapshot(uint8_t idx, BlindInfo &out);
uint8_t getAllBlindsSnapshot(BlindInfo *out, uint8_t maxOut);
uint8_t getSniffedSnapshot(DiscoveredDevice *out, uint8_t maxOut);
DiagStats getDiagStats();

// Mutex-guarded RF onboarding & direct test primitives (safe to call from Setup Portal / Serial)
enum class PairResult : uint8_t {
  Ok, Unavailable, NoKey, Busy, Full, Stale, NotFound, InvalidReply, Unsupported,
  NoHandshake, Refused, NotConfirmed, Unverified, Failed, SaveFailed
};
PairResult scanPairedDevices(DiscoveredDevice *out, uint8_t maxOut, uint8_t &count);
const char *pairResultCode(PairResult result);
PairResult pairNewDevice(DiscoveredDevice &outDev);
PairResult scanCandidates(DiscoveredDevice (&out)[MAX_BLINDS], uint8_t &count);
PairResult pairCandidate(const uint8_t dst[3], DiscoveredDevice &outDev);
bool testCommandByDst(const uint8_t dst[3], const char *action);
bool testPosByDst(const uint8_t dst[3], int openPct);
bool testTiltByDst(const uint8_t dst[3], int openPct);

// Non-blocking 2W Key Extraction responder
bool armKeyExtract(uint32_t windowMs = 120000UL);
void disarmKeyExtract();
const char *getExtractStateStr();

}  // namespace iohc_rf
