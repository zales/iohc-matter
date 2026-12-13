#pragma once

#include <stdint.h>

// The Matter endpoint starts unreachable. Only acknowledge a change after a successful write.
class Reachability {
  bool published = false;
  uint32_t retryAt = 0;

 public:
  bool retryDue(uint32_t now) const { return retryAt && (int32_t)(now - retryAt) >= 0; }

  template <typename Write>
  void sync(bool seen, uint32_t now, Write write) {
    if (seen == published) {
      retryAt = 0;
    } else if (!retryAt || retryDue(now)) {
      if (write(seen)) {
        published = seen;
        retryAt = 0;
      } else {
        retryAt = (now + 5000UL) | 1UL;
      }
    }
  }
};
