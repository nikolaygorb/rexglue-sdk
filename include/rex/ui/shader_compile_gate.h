/**
 * @file        ui/shader_compile_gate.h
 * @brief       When the shader compilation screen is shown and the title is started
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::ui {

// The title's start is held until its stored shaders and pipelines are made.
// The screen appears only when that lasts, and the start never depends on it
// alone: a stall, or the player, ends the wait (the rest is made in the
// background, as without the screen).
class ShaderCompileGate {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kMinShown{500};
  static constexpr std::chrono::seconds kStalledAfter{60};

  enum class State { kWaiting, kShown, kDone, kSkipped, kStalled };

  // show_after: how long the wait may last without the screen; 0 or less shows
  // it always, for kMinShown at least.
  ShaderCompileGate(Clock::time_point start, std::chrono::milliseconds show_after)
      : show_after_(show_after), start_(start), last_progress_(start) {}

  // loaded: the storage is read and everything in it handed out; before that
  // `total` may still be 0 or change.
  State Update(Clock::time_point now, bool loaded, uint32_t done, uint32_t total, bool skip) {
    if (state_ != State::kWaiting && state_ != State::kShown) {
      return state_;
    }
    if (done != last_done_ || total != last_total_ || loaded != last_loaded_) {
      last_done_ = done;
      last_total_ = total;
      last_loaded_ = loaded;
      last_progress_ = now;
    }
    if (skip) {
      return state_ = State::kSkipped;
    }
    if (state_ == State::kWaiting && show_after_.count() <= 0) {
      state_ = State::kShown;
      shown_since_ = now;
    }
    if (loaded && done >= total) {
      // Not a flash.
      if (state_ == State::kWaiting || now - shown_since_ >= kMinShown) {
        state_ = State::kDone;
      }
      return state_;
    }
    if (now - last_progress_ >= kStalledAfter) {
      return state_ = State::kStalled;
    }
    if (state_ == State::kWaiting && now - start_ >= show_after_) {
      state_ = State::kShown;
      shown_since_ = now;
    }
    return state_;
  }

 private:
  State state_ = State::kWaiting;
  std::chrono::milliseconds show_after_;
  Clock::time_point start_;
  Clock::time_point shown_since_{};
  Clock::time_point last_progress_;
  uint32_t last_done_ = 0;
  uint32_t last_total_ = 0;
  bool last_loaded_ = false;
};

// The bar's fill, 0 to 1, moved from `shown` towards the progress over `dt`
// seconds: smoothly, never back, and full once done.
inline float AdvanceShaderCompileBar(float shown, uint32_t done, uint32_t total, float dt) {
  if (!total) {
    return shown;
  }
  const float target = float(std::min(done, total)) / float(total);
  if (target <= shown) {
    return shown;
  }
  const float next = shown + (target - shown) * (1.0f - std::exp(-std::max(dt, 0.0f) * 10.0f));
  return target - next < 0.001f ? target : next;
}

// The text's opacity `seconds` after the screen appeared: a slow pulse that is
// always readable.
inline float ShaderCompilePulse(float seconds) {
  constexpr float kPeriod = 2.0f, kLowest = 0.45f;
  const float wave = 0.5f + 0.5f * std::cos(seconds * (6.2831853f / kPeriod));
  return kLowest + (1.0f - kLowest) * wave;
}

// "label (k/m)"; the label alone while there is nothing to count.
inline std::string FormatShaderCompileText(const char* label, uint32_t done, uint32_t total) {
  return total ? fmt::format("{} ({}/{})", label, std::min(done, total), total)
               : std::string(label);
}

}  // namespace rex::ui
