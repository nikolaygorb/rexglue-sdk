/**
 * @brief Short audio ramps at the boundaries of an underrun.
 * @copyright Copyright (c) 2026 ReXGlue fork contributors
 * @license BSD 3-Clause License
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

namespace rex::audio {

class GapRamp {
 public:
  static constexpr size_t kRampSamples = 48;  // 1 ms at 48 kHz.

  void Audio(std::span<float> samples, size_t channels, bool muted = false) {
    if (!Valid(samples, channels)) return;
    SetChannels(channels);
    if (muted) {
      last_.fill(0.0f);
      in_gap_ = false;
      played_ = false;
      return;
    }
    if (in_gap_ && played_) {
      const size_t count = std::min(kRampSamples, samples.size() / channels);
      for (size_t i = 0; i < count; ++i) {
        const float gain = float(i + 1) / float(count);
        for (size_t channel = 0; channel < channels; ++channel) {
          samples[i * channels + channel] *= gain;
        }
      }
    }
    for (size_t channel = 0; channel < channels; ++channel) {
      last_[channel] = samples[samples.size() - channels + channel];
    }
    played_ = true;
    in_gap_ = false;
  }

  void Silence(std::span<float> samples, size_t channels, bool muted = false) {
    std::fill(samples.begin(), samples.end(), 0.0f);
    if (!Valid(samples, channels)) return;
    SetChannels(channels);
    if (played_ && !in_gap_ && !muted) {
      const size_t count = std::min(kRampSamples, samples.size() / channels);
      for (size_t i = 0; i < count; ++i) {
        const float gain = 1.0f - float(i + 1) / float(count);
        for (size_t channel = 0; channel < channels; ++channel) {
          samples[i * channels + channel] = last_[channel] * gain;
        }
      }
    }
    last_.fill(0.0f);
    in_gap_ = true;
    if (muted) played_ = false;
  }

 private:
  bool Valid(std::span<float> samples, size_t channels) const {
    return channels != 0 && channels <= last_.size() && !samples.empty() && samples.size() % channels == 0;
  }
  void SetChannels(size_t channels) {
    if (channels != channels_) {
      channels_ = channels;
      played_ = in_gap_ = false;
      last_.fill(0.0f);
    }
  }
  std::array<float, 6> last_{};
  size_t channels_ = 0;
  bool played_ = false;
  bool in_gap_ = false;
};

inline float AudioFrequencyRatio(double guest_scalar) {
  return std::isfinite(guest_scalar) && guest_scalar > 0.0
             ? static_cast<float>(std::clamp(guest_scalar, 0.01, 100.0))
             : 1.0f;
}

}  // namespace rex::audio
