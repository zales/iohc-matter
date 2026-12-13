#pragma once

#include <string.h>
#include "iohc_crypto.h"
#include "iohc_frame.h"
#include "iohc_rf.h"

namespace iohc_rf {

inline DiscoveredDevice discoveryInfo(const iohc::Frame &reply, float rssi) {
  DiscoveredDevice d{};
  memcpy(d.dst, reply.src, 3);
  const uint16_t type = (uint16_t(reply.data[0]) << 8) | reply.data[1];
  d.devType = type >> 6;
  d.subType = type & 0x3F;
  d.mfr = reply.data[5];
  d.rssi = rssi;
  d.hasTilt = iohc_codec::isTiltDevType(d.devType);
  d.lowPower = reply.dataLen >= 9 && (reply.data[6] & 3) == 1;
  return d;
}

inline iohc_store::CoverKind discoveredKind(const DiscoveredDevice &d) {
  using iohc_store::CoverKind;
  if (d.devType == 3) return CoverKind::EXTERIOR_SHADE;
  if (d.devType == 16) return CoverKind::HORIZONTAL_AWNING;
  if (d.devType == 19) return CoverKind::CURTAIN_TRACK;
  if (d.hasTilt) return CoverKind::VENETIAN_TILT;
  return CoverKind::ROLLER_LIFT;
}

inline PairResult pairingReady(bool ready, bool key, bool busy, uint8_t count) {
  if (!ready) return PairResult::Unavailable;
  if (!key) return PairResult::NoKey;
  if (busy) return PairResult::Busy;
  return count >= MAX_BLINDS ? PairResult::Full : PairResult::Ok;
}

// A timeout is optional for this exchange only. Do not retry an explicit refusal or RF fault.
template <typename Attempt>
PairResult confirmDiscovery(Attempt attempt) {
  for (unsigned i = 0; i < 3; ++i) {
    const auto result = attempt(i == 1, 1500U);
    if (result != PairResult::NotFound) return result;
  }
  return PairResult::NotFound;
}

// A discovery reply is an invitation to pair, not proof of ownership or calibration.
class PairingCandidates {
  DiscoveredDevice devices[MAX_BLINDS]{};
  uint8_t count = 0;
  uint32_t scannedAt = 0;

 public:
  void clear() { count = 0; }

  static bool isReplyFor(const iohc::Frame &f, const uint8_t bridge[3], uint8_t command = 0x29) {
    constexpr uint8_t zero[3] = {};
    constexpr uint8_t all[3] = {0xff, 0xff, 0xff};
    return f.isTwoWay() && f.cmd == command && f.dataLen >= 7 && memcmp(f.dst, bridge, 3) == 0 &&
           memcmp(f.src, bridge, 3) != 0 && memcmp(f.src, zero, 3) != 0 &&
           memcmp(f.src, all, 3) != 0 && memcmp(f.src, iohc::BROADCAST_DISCOVER, 3) != 0;
  }

  void add(const DiscoveredDevice &d) {
    if (!iohc_codec::isCoverDevType(d.devType)) return;
    for (uint8_t i = 0; i < count; ++i) {
      if (memcmp(devices[i].dst, d.dst, 3) == 0) return;
    }
    if (count < MAX_BLINDS) devices[count++] = d;
  }

  uint8_t finish(uint32_t now, DiscoveredDevice (&out)[MAX_BLINDS]) {
    scannedAt = now;
    memcpy(out, devices, count * sizeof(*out));
    return count;
  }

  bool take(const uint8_t dst[3], uint32_t now, DiscoveredDevice &selected) {
    if (now - scannedAt >= 60000) clear();
    for (uint8_t i = 0; i < count; ++i) {
      if (memcmp(devices[i].dst, dst, 3) != 0) continue;
      selected = devices[i];
      clear();
      return true;
    }
    return false;
  }

  static bool matches(const DiscoveredDevice &a, const DiscoveredDevice &b) {
    return memcmp(a.dst, b.dst, 3) == 0 && a.devType == b.devType &&
           a.subType == b.subType && a.mfr == b.mfr;
  }
};

}  // namespace iohc_rf
