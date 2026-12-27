/**
 * @file        rex/kernel/xam/dialog_input.h
 * @brief       What the system dialogs (XamShow*UI) take from a gamepad and a
 *              text box
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <rex/input/input.h>

namespace rex::kernel::xam {

// The buttons a dialog knows. The left stick moves like the d-pad.
constexpr uint16_t DialogButtons(uint16_t buttons, int16_t thumb_lx, int16_t thumb_ly) {
  using namespace rex::input;
  constexpr int32_t kStickPress = 16384;
  uint32_t result = buttons & (X_INPUT_GAMEPAD_DPAD_UP | X_INPUT_GAMEPAD_DPAD_DOWN |
                               X_INPUT_GAMEPAD_DPAD_LEFT | X_INPUT_GAMEPAD_DPAD_RIGHT |
                               X_INPUT_GAMEPAD_START | X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_B);
  result |= thumb_ly > kStickPress ? X_INPUT_GAMEPAD_DPAD_UP : 0;
  result |= thumb_ly < -kStickPress ? X_INPUT_GAMEPAD_DPAD_DOWN : 0;
  result |= thumb_lx < -kStickPress ? X_INPUT_GAMEPAD_DPAD_LEFT : 0;
  result |= thumb_lx > kStickPress ? X_INPUT_GAMEPAD_DPAD_RIGHT : 0;
  return static_cast<uint16_t>(result);
}

// Carries the buttons from the thread that reads the gamepads to the one that
// draws the dialog.
class DialogPad {
 public:
  // The gamepads' buttons now. One held since before the dialog, such as the
  // press that made the title ask, counts only once it was released.
  void Update(uint16_t buttons) {
    ignored_ &= buttons;
    const uint16_t held = buttons & static_cast<uint16_t>(~ignored_);
    pressed_.fetch_or(held);
    held_.store(held);
  }

  // The buttons down for the frame being drawn, with those pressed and
  // released since the one before.
  uint16_t Take() {
    const uint16_t pressed = pressed_.exchange(0);
    return pressed | held_.load();
  }

 private:
  uint16_t ignored_ = 0xFFFF;
  std::atomic<uint16_t> pressed_{0};
  std::atomic<uint16_t> held_{0};
};

// The length in bytes of the longest start of the UTF-8 text that takes no more
// than max_units UTF-16 units (xenia-edge fe411e39f).
constexpr size_t FitUtf16Length(std::string_view text, size_t max_units) {
  size_t units = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const uint8_t byte = static_cast<uint8_t>(text[i]);
    if ((byte & 0xC0) == 0x80) {
      continue;
    }
    // Four bytes are a surrogate pair.
    const size_t width = byte >= 0xF0 ? 2 : 1;
    if (units + width > max_units) {
      return i;
    }
    units += width;
  }
  return text.size();
}

}  // namespace rex::kernel::xam
