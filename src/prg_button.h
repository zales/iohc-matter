#pragma once

#include <stdint.h>

namespace heltec_ui {

class PrgButton {
 public:
  enum class Event { None, Single, Double, SetupHint, Setup, Decommission };

  Event update(bool pressed, bool setupMode, uint32_t now) {
    if (pressed && !down) {
      down = true;
      pressedAt = now;
      hinted = reset = false;
    } else if (pressed && !setupMode) {
      uint32_t held = now - pressedAt;
      if (!reset && held >= 6000) {
        reset = hinted = true;
        pending = false;
        return Event::Decommission;
      }
      if (!hinted && held >= 2200) {
        hinted = true;
        pending = false;
        return Event::SetupHint;
      }
    } else if (!pressed && down) {
      down = false;
      uint32_t held = now - pressedAt;
      if (reset) return Event::None;
      if (held >= 2200) {
        pending = false;
        return setupMode ? Event::None : Event::Setup;
      }
      if (held >= 35) {
        if (pending) {
          pending = false;
          return Event::Double;
        }
        pending = true;
        releasedAt = now;
      }
    }
    if (pending && now - releasedAt >= 380) {
      pending = false;
      return Event::Single;
    }
    return Event::None;
  }

 private:
  uint32_t pressedAt = 0;
  uint32_t releasedAt = 0;
  bool down = false;
  bool pending = false;
  bool hinted = false;
  bool reset = false;
};

}  // namespace heltec_ui
