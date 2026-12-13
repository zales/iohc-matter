#pragma once

#include <stdint.h>

namespace iohc_rf {

class RadioStartup {
  bool initialized = false;
  bool running = false;
  bool retry = false;
  uint32_t lastAttempt = 0;

 public:
  bool service(uint32_t now, bool allowTask, bool (*init)(), bool (*start)()) {
    if (running || (retry && now - lastAttempt < 5000UL)) return running;
    if (!initialized) initialized = init();
    if (initialized && allowTask) running = start();
    retry = !initialized || (allowTask && !running);
    lastAttempt = now;
    return running;
  }
};

}  // namespace iohc_rf
