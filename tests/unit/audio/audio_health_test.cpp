/**
 * @file        audio/audio_health_test.cpp
 * @brief       Audio health counters: gaps, fewest queued frames, slowest callback, windows
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_test_macros.hpp>

#include <rex/audio/audio_health.h>

using rex::audio::AudioHealth;

TEST_CASE("Partial SDL silence contributes its actual sample duration", "[audio]") {
  AudioHealth health;
  health.AddSilentSamples(17, 17);
  health.AddSilentSamples(31, 48);
  auto window = health.Take();
  CHECK(window.gaps == 1);
  CHECK(window.silent_samples == 48);
  CHECK(window.longest_gap_samples == 48);
  CHECK(window.silent_frames == 1);
}

TEST_CASE("A run of silence is one gap of its length", "[audio][health]") {
  AudioHealth health;
  health.AddQueuedFrame(3);
  for (uint32_t run = 1; run <= 3; ++run) {
    health.AddSilentFrame(run);
  }
  health.AddQueuedFrame(5);
  health.AddSilentFrame(1);

  const AudioHealth::Window window = health.Take();
  CHECK(window.gaps == 2);
  CHECK(window.silent_frames == 4);
  CHECK(window.longest_gap_frames == 3);
  CHECK(window.min_queue == 3);
  CHECK(window.Notable(10667));
}

TEST_CASE("Take starts a new window", "[audio][health]") {
  AudioHealth health;
  health.AddSilentFrame(1);
  health.AddQueuedFrame(0);
  health.AddCallback(20000);
  health.AddXmaOpen();
  health.Take();

  const AudioHealth::Window window = health.Take();
  CHECK(window.gaps == 0);
  CHECK(window.silent_frames == 0);
  CHECK(window.longest_gap_frames == 0);
  CHECK(window.min_queue == AudioHealth::kNoQueueSample);
  CHECK(window.callbacks == 0);
  CHECK(window.slowest_callback_us == 0);
  CHECK(window.xma_opens == 0);
  CHECK_FALSE(window.Notable(10667));
}

TEST_CASE("A gap still running in a new window is not a new gap", "[audio][health]") {
  AudioHealth health;
  health.AddSilentFrame(1);
  health.AddSilentFrame(2);
  health.Take();
  health.AddSilentFrame(3);

  const AudioHealth::Window window = health.Take();
  CHECK(window.gaps == 0);
  CHECK(window.silent_frames == 1);
  CHECK(window.longest_gap_frames == 3);
  // A stopped guest is not logged every window.
  CHECK_FALSE(window.Notable(10667));
}

TEST_CASE("Only a callback slower than the limit makes a window notable", "[audio][health]") {
  AudioHealth health;
  health.AddCallback(4000);
  health.AddCallback(10667);
  health.AddXmaOpen();
  health.AddXmaOpen();
  AudioHealth::Window window = health.Take();
  CHECK(window.callbacks == 2);
  CHECK(window.slowest_callback_us == 10667);
  CHECK(window.xma_opens == 2);
  CHECK_FALSE(window.Notable(10667));

  health.AddCallback(10668);
  window = health.Take();
  CHECK(window.Notable(10667));
}
