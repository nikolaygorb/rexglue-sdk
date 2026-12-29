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
      Reset();
      return;
    }
    if (in_gap_ && played_) {
      origin_ = last_;
      progress_ = 0;
      fading_in_ = true;
    }
    if (fading_in_) {
      const size_t count = std::min(kRampSamples - progress_, samples.size() / channels);
      for (size_t i = 0; i < count; ++i) {
        const float gain = float(++progress_) / float(kRampSamples);
        for (size_t channel = 0; channel < channels; ++channel) {
          auto& sample = samples[i * channels + channel];
          sample = gain * sample + (1.0f - gain) * origin_[channel];
        }
      }
      fading_in_ = progress_ < kRampSamples;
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
    if (muted) {
      Reset();
      return;
    }
    if (!in_gap_) {
      origin_ = last_;
      progress_ = 0;
      fading_in_ = false;
    }
    if (played_) {
      const size_t count = std::min(kRampSamples - progress_, samples.size() / channels);
      for (size_t i = 0; i < count; ++i) {
        const float gain = 1.0f - float(++progress_) / float(kRampSamples);
        for (size_t channel = 0; channel < channels; ++channel) {
          samples[i * channels + channel] = origin_[channel] * gain;
        }
      }
    }
    for (size_t channel = 0; channel < channels; ++channel) {
      last_[channel] = samples[samples.size() - channels + channel];
    }
    in_gap_ = true;
  }

  void Reset() {
    last_.fill(0.0f);
    origin_.fill(0.0f);
    progress_ = 0;
    played_ = in_gap_ = fading_in_ = false;
  }

 private:
  bool Valid(std::span<float> samples, size_t channels) const {
    return channels != 0 && channels <= last_.size() && !samples.empty() && samples.size() % channels == 0;
  }
  void SetChannels(size_t channels) {
    if (channels != channels_) {
      channels_ = channels;
      Reset();
    }
  }
  std::array<float, 6> last_{};
  std::array<float, 6> origin_{};
  size_t progress_ = 0;
  size_t channels_ = 0;
  bool played_ = false;
  bool in_gap_ = false;
  bool fading_in_ = false;
};

// SDL requests bytes, but silence must consist of whole interleaved samples.
constexpr size_t SilenceSampleFrames(size_t bytes, size_t channels, size_t max_frames) {
  const size_t stride = sizeof(float) * channels;
  return stride ? std::min(max_frames, bytes / stride + (bytes % stride != 0)) : 0;
}

inline float AudioFrequencyRatio(double guest_scalar) {
  return std::isfinite(guest_scalar) && guest_scalar > 0.0
             ? static_cast<float>(std::clamp(guest_scalar, 0.01, 100.0))
             : 1.0f;
}

}  // namespace rex::audio
