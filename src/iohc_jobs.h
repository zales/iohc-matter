#pragma once

#include <string.h>
#include "iohc_rf.h"

namespace iohc_rf {

struct RfJob {
  uint8_t blindIdx;
  JobType type;
  uint8_t value;
};

// A full shade scene fits even behind a full round of startup polls.
class JobQueue {
  static constexpr size_t CAPACITY = 3 * MAX_BLINDS;
  RfJob jobs[CAPACITY];
  size_t count = 0;
  uint32_t stops = 0;

 public:
  // Never replay queued movements after a radio outage. Keep priority STOPs.
  void discardPendingMoves() { count = 0; }

  bool push(RfJob job) {
    if (job.blindIdx >= MAX_BLINDS) return false;
    if (job.type == JobType::STOP) {
      stops |= 1UL << job.blindIdx;
      size_t kept = 0;
      for (size_t i = 0; i < count; ++i) {
        if (jobs[i].blindIdx != job.blindIdx || jobs[i].type == JobType::POLL)
          jobs[kept++] = jobs[i];
      }
      count = kept;
      return true;
    }
    if (count == CAPACITY) return false;
    jobs[count++] = job;
    return true;
  }

  bool scene(const char *name, const BlindInfo *blinds, uint8_t n) {
    if (!name || !n || n > MAX_BLINDS) return false;
    JobType type;
    bool shade = strcmp(name, "shade") == 0;
    if (shade || strcmp(name, "close") == 0) type = JobType::CLOSE;
    else if (strcmp(name, "open") == 0) type = JobType::OPEN;
    else if (strcmp(name, "stop") == 0) type = JobType::STOP;
    else if (strcmp(name, "poll") == 0) type = JobType::POLL;
    else return false;

    size_t before = count;
    for (uint8_t i = 0; i < n; ++i) {
      bool tilt = shade && blinds[i].kind == (uint8_t)iohc_store::CoverKind::VENETIAN_TILT;
      if (!push({i, type, 0}) || (tilt && !push({i, JobType::SET_TILT, 50}))) {
        count = before;
        return false;
      }
    }
    return true;
  }

  bool pop(RfJob &out) {
    if (stops) {
      uint8_t idx = (uint8_t)__builtin_ctz(stops);
      stops &= stops - 1;
      out = {idx, JobType::STOP, 0};
      return true;
    }
    if (!count) return false;
    out = jobs[0];
    --count;
    memmove(jobs, jobs + 1, count * sizeof(RfJob));
    return true;
  }

  void removeBlind(uint8_t idx) {
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
      if (jobs[i].blindIdx == idx) continue;
      if (jobs[i].blindIdx > idx) --jobs[i].blindIdx;
      jobs[kept++] = jobs[i];
    }
    count = kept;
    uint32_t lower = (1UL << idx) - 1;
    stops = (stops & lower) | ((stops >> 1) & ~lower);
  }
};

inline void acceptStatus(BlindInfo &b, const iohc_codec::ParsedStatus &ps, float rssi, uint32_t now) {
  b.seen = true;
  b.pollFailures = 0;
  b.lastSeenMs = now;
  b.state = ps.state;
  b.rssi = rssi;
  if (ps.pos >= 0) b.pos = ps.pos;
  if (ps.targetPos >= 0) b.targetPos = ps.targetPos;
  if (ps.tilt >= 0) b.tilt = ps.tilt;
  if (ps.targetTilt >= 0) b.targetTilt = ps.targetTilt;
  else if (b.state != MotorState::Moving && ps.tilt >= 0) b.targetTilt = ps.tilt;

  b.nextPollMs = 0;
  if (b.state == MotorState::Moving) {
    uint32_t waitMs = (ps.remS > 0 && ps.remS < 60) ? (ps.remS + 2) * 1000UL : 3500UL;
    b.nextPollMs = (now + waitMs) | 1UL;
  }
}

inline void markOffline(BlindInfo &b) {
  b.state = MotorState::Offline;
  b.seen = false;
  b.pos = b.tilt = b.targetPos = b.targetTilt = -1;
  b.nextPollMs = 0;
}

inline bool expireMotion(BlindInfo &b, uint32_t now) {
  if (b.state != MotorState::Moving || now - b.lastSeenMs < 75000UL) return false;
  markOffline(b);
  return true;
}

inline bool failedPoll(BlindInfo &b, uint32_t now) {
  if (!b.seen) return false;
  if (expireMotion(b, now)) return true;
  if (++b.pollFailures >= 3) {
    markOffline(b);
    return true;
  }
  if (!b.nextPollMs) b.nextPollMs = (now + 5000UL) | 1UL;
  return false;
}

inline int takeDuePoll(BlindInfo *blinds, uint8_t count, uint32_t now) {
  for (uint8_t i = 0; i < count; ++i) {
    if (blinds[i].nextPollMs && (int32_t)(now - blinds[i].nextPollMs) >= 0) {
      blinds[i].nextPollMs = 0;
      return i;
    }
  }
  return -1;
}

class BackgroundPoller {
  uint32_t lastRoundMs = 0;
  uint8_t cursor = 0;

 public:
  int next(const BlindInfo *blinds, uint8_t count, uint32_t now) {
    if (now - lastRoundMs < 30000UL) return -1;
    lastRoundMs = now;
    for (uint8_t i = 0; i < count; ++i) {
      if (blinds[i].state == MotorState::Moving || blinds[i].nextPollMs) return -1;
    }
    for (uint8_t n = 0; n < count; ++n) {
      uint8_t i = (cursor + n) % count;
      const auto &b = blinds[i];
      // Compare ages, not absolute timestamps: millis() wraps every 49.7 days.
      if ((b.seen && now - b.lastSeenMs < 180000UL) ||
          (b.lastPollMs && now - b.lastPollMs < 180000UL)) continue;
      cursor = (i + 1) % count;
      return i;
    }
    return -1;
  }
};

}  // namespace iohc_rf
