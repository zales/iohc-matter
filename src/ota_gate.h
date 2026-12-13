#pragma once

#include <atomic>
#include <stdint.h>
#include <time.h>

inline uint32_t nightlyOtaDay(const tm &local, uint16_t jitterSec, uint32_t lastDay) {
  if (local.tm_hour != 1 || local.tm_min >= 10 || local.tm_min * 60 + local.tm_sec < jitterSec) return 0;
  uint32_t day = (local.tm_year + 1900) * 10000UL + (local.tm_mon + 1) * 100UL + local.tm_mday;
  return day == lastDay ? 0 : day;
}

class OtaGate {
 public:
  enum class Owner : uint8_t { Idle, Matter, Restart };

  bool acquire(Owner owner) {
    Owner expected = Owner::Idle;
    return owner != Owner::Idle && current.compare_exchange_strong(expected, owner);
  }

  void release(Owner owner) { current.compare_exchange_strong(owner, Owner::Idle); }
  bool matterActive() const { return current.load() == Owner::Matter; }

 private:
  std::atomic<Owner> current{Owner::Idle};
};

inline OtaGate otaGate;
