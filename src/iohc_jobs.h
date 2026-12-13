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

inline bool expireMotion(BlindInfo &b, uint32_t now) {
  if (b.state != 4 || (b.pollFailures < 3 && now - b.lastSeenMs < 75000UL)) return false;
  b.state = 0xff;
  b.seen = false;
  b.pos = b.tilt = b.targetPos = b.targetTilt = -1;
  b.nextPollMs = 0;
  return true;
}

inline bool failedFollowUp(BlindInfo &b, uint32_t now) {
  if (b.state != 4) return false;
  ++b.pollFailures;
  if (expireMotion(b, now)) return true;
  b.nextPollMs = (now + 5000UL) | 1UL;
  return false;
}

}  // namespace iohc_rf
