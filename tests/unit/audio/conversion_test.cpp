/**
 * @file        audio/conversion_test.cpp
 * @brief       Tests for the guest mix to host output conversion
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

#include <rex/audio/conversion.h>
#include <rex/audio/gap_ramp.h>
#include <rex/audio/downmix.h>

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();

// The guest mix arrives big-endian, one channel after another.
std::vector<float> GuestMix(const std::vector<std::vector<float>>& channels) {
  std::vector<float> mix;
  for (const auto& channel : channels) {
    for (float sample : channel) {
      uint32_t bits;
      std::memcpy(&bits, &sample, sizeof(bits));
      bits = rex::byte_swap(bits);
      std::memcpy(&sample, &bits, sizeof(bits));
      mix.push_back(sample);
    }
  }
  return mix;
}

}  // namespace

TEST_CASE("Audio gap boundaries ramp once and uninterrupted audio is unchanged", "[audio]") {
  for (size_t channels : {2u, 6u}) {
    rex::audio::GapRamp ramp;
    std::vector<float> frame(256 * channels, 0.75f);
    const auto original = frame;
    ramp.Audio(frame, channels);
    CHECK(frame == original);
    ramp.Audio(frame, channels);
    CHECK(frame == original);
    ramp.Silence(frame, channels);
    CHECK(frame.front() > 0.0f);
    CHECK(frame.front() < 0.75f);
    CHECK(frame[48 * channels] == 0.0f);
    ramp.Silence(frame, channels);
    CHECK(std::all_of(frame.begin(), frame.end(), [](float v) { return v == 0.0f; }));
    frame = original;
    ramp.Audio(frame, channels);
    CHECK(frame.front() > 0.0f);
    CHECK(frame.front() < 0.75f);
    CHECK(frame[48 * channels] == 0.75f);
    frame = original;
    ramp.Audio(frame, channels);
    CHECK(frame == original);
    ramp.Silence(frame, channels, true);
    CHECK(std::all_of(frame.begin(), frame.end(), [](float v) { return v == 0.0f; }));
  }
}

TEST_CASE("SDL audio frequency follows a valid guest time scalar", "[audio]") {
  using rex::audio::AudioFrequencyRatio;
  CHECK(AudioFrequencyRatio(1.0) == 1.0f);
  CHECK(AudioFrequencyRatio(0.5) == 0.5f);
  CHECK(AudioFrequencyRatio(2.0) == 2.0f);
  CHECK(AudioFrequencyRatio(0.0) == 1.0f);
  CHECK(AudioFrequencyRatio(std::numeric_limits<double>::quiet_NaN()) == 1.0f);
  CHECK(AudioFrequencyRatio(200) == 100.0f);
}

TEST_CASE("Audio short underruns retain their ramp across callback chunks", "[audio]") {
  rex::audio::GapRamp ramp;
  std::vector<float> audio(96, 1.0f);
  ramp.Audio(audio, 2);
  std::array<float, 2> one{};
  ramp.Silence(one, 2);
  CHECK(one[0] == 47.0f / 48.0f);
  std::vector<float> rest(17 * 2);
  ramp.Silence(rest, 2);
  CHECK(rest.back() == 30.0f / 48.0f);
  std::array<float, 2> resumed{0.25f, 0.25f};
  ramp.Audio(resumed, 2);
  CHECK(resumed[0] > 0.25f);
  CHECK(resumed[0] < rest.back());
  std::vector<float> fade(47 * 2, 0.25f);
  ramp.Audio(fade, 2);
  CHECK(fade.back() == 0.25f);
  CHECK(rex::audio::SilenceSampleFrames(1, 2, 256) == 1);
  CHECK(rex::audio::SilenceSampleFrames(32, 2, 256) == 4);
  CHECK(rex::audio::SilenceSampleFrames(5000, 6, 32) == 32);
}

TEST_CASE("SDL audio callback snapshots complete mix updates", "[audio]") {
  using namespace rex::audio;
  OutputMix saved;
  REQUIRE(TryGetOutputMix(saved));
  struct RestoreMix { OutputMix saved; ~RestoreMix() { SetOutputMix(saved); } } restore{saved};
  OutputMix first, second;
  first.stereo.center = first.surround.center = first.gain = 1.0f;
  second.stereo.center = second.surround.center = second.gain = 2.0f;
  SetOutputMix(first);
  std::jthread writer([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      SetOutputMix(first);
      SetOutputMix(second);
    }
  });
  OutputMix snapshot = first;
  for (size_t i = 0; i < 2048; ++i) {
    TryGetOutputMix(snapshot);
    CHECK(snapshot.stereo.center == snapshot.gain);
    CHECK(snapshot.surround.center == snapshot.gain);
  }
}

TEST_CASE("The stereo fold plays a non-finite mix as silence", "[audio]") {
  const std::vector<float> silent(4, 0.0f);
  const auto input = GuestMix(
      {{kNaN, kInf, -kInf, 4.0f}, {-4.0f, 0.0f, 0.0f, 0.0f}, silent, silent, silent, silent});
  // Fronts only, at unity, so each side is its front channel clamped.
  const rex::audio::StereoFold fold = {
      .center = 0.0f, .surround = 0.0f, .lfe = 0.0f, .scale = 1.0f};
  std::vector<float> output(8);
  rex::audio::conversion::sequential_6_BE_to_interleaved_2_LE(output.data(), input.data(), 4, fold,
                                                              1.0f);
  REQUIRE(output == std::vector<float>{0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f});
}

TEST_CASE("The 5.1 passthrough plays a non-finite mix as silence", "[audio]") {
  const std::vector<float> silent(2, 0.0f);
  const auto input =
      GuestMix({{kNaN, -kInf}, {kInf, 0.25f}, {8.0f, -8.0f}, silent, silent, silent});
  std::vector<float> output(12);
  rex::audio::conversion::sequential_6_BE_to_interleaved_6_LE(output.data(), input.data(), 2, {},
                                                              1.0f);
  REQUIRE(output == std::vector<float>{0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f,  //
                                       0.0f, 0.25f, -1.0f, 0.0f, 0.0f, 0.0f});
}

TEST_CASE("The soft limiter is linear to its knee and rounds off above it", "[audio]") {
  using rex::audio::conversion::soft_limit;
  REQUIRE(soft_limit(0.5f) == 0.5f);
  REQUIRE(soft_limit(-0.8f) == -0.8f);
  const float loud = soft_limit(4.0f);
  REQUIRE(loud > 0.8f);
  REQUIRE(loud <= 1.0f);
  REQUIRE(soft_limit(-4.0f) == -loud);
  REQUIRE(soft_limit(kNaN) == 0.0f);
  REQUIRE(soft_limit(kInf) == 0.0f);
}

TEST_CASE("The limited stereo fold folds as the plain one below the knee", "[audio]") {
  const std::vector<float> silent(2, 0.0f);
  const auto input = GuestMix({{0.25f, 0.9f}, {-0.5f, kNaN}, silent, silent, silent, silent});
  const rex::audio::StereoFold fold = {
      .center = 0.0f, .surround = 0.0f, .lfe = 0.0f, .scale = 1.0f};
  std::vector<float> output(4);
  rex::audio::conversion::sequential_6_BE_to_interleaved_2_LE_limited(output.data(), input.data(),
                                                                      2, fold, 1.0f);
  REQUIRE(output[0] == 0.25f);
  REQUIRE(output[1] == -0.5f);
  // Above the knee: rounded off (0.8 + 0.2 tanh(0.5) for 0.9); non-finite: silence.
  REQUIRE(output[2] > 0.8f);
  REQUIRE(output[2] < 0.9f);
  REQUIRE(output[3] == 0.0f);
}
