/**
 * @file        rex/graphics/shader_hold.h
 * @brief       How long a loading screen stays for the shaders of what was loaded
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <cstdint>

namespace rex::graphics {

// A title asks at the end of a load, every frame or more often, whether to stay
// on its loading screen. It never does for longer than allowed, nor when
// nothing gets done.
class ShaderHold {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kStalledAfter{1000};
  // Without a question for this long, the next one is about another load.
  static constexpr std::chrono::milliseconds kNextLoadAfter{1000};

  // pending: what isn't made yet; at most `max_hold` from the first question
  // of a load (0 or less: never).
  bool Update(Clock::time_point now, uint32_t pending, std::chrono::milliseconds max_hold) {
    if (!asked_ || now - last_asked_ >= kNextLoadAfter) {
      asked_ = true;
      released_ = false;
      start_ = last_progress_ = now;
      last_pending_ = pending;
    }
    last_asked_ = now;
    if (pending != last_pending_) {
      last_pending_ = pending;
      last_progress_ = now;
    }
    // Once for a load: what comes after is of the game going on.
    released_ |= !pending || now - start_ >= max_hold || now - last_progress_ >= kStalledAfter;
    return !released_;
  }

  // Of the load asked about.
  std::chrono::milliseconds held() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(last_asked_ - start_);
  }

 private:
  bool asked_ = false;
  bool released_ = false;
  uint32_t last_pending_ = 0;
  Clock::time_point start_{};
  Clock::time_point last_asked_{};
  Clock::time_point last_progress_{};
};

}  // namespace rex::graphics
