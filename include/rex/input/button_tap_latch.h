/**
 * @brief Keeps a brief button press until the guest or UI reads the pad.
 * @copyright Copyright (c) 2026 ReXGlue fork contributors
 * @license BSD 3-Clause License
 */
#pragma once

#include <cstdint>
#include <utility>

namespace rex::input {

// Used under the driver's device-state lock. The game and UI have independent
// pending masks so an overlay's poll cannot consume the guest's button press.
class ButtonTapLatch {
 public:
  void Press(uint16_t buttons) {
    game_ |= buttons;
    ui_ |= buttons;
  }
  uint16_t Read(uint16_t held, bool ui) {
    return held | std::exchange(ui ? ui_ : game_, uint16_t(0));
  }
  void Clear() { game_ = ui_ = 0; }

 private:
  uint16_t game_ = 0;
  uint16_t ui_ = 0;
};

}  // namespace rex::input
