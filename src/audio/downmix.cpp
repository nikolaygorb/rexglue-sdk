/**
 * @file        audio/downmix.cpp
 * @brief       Output-stage mix parameters: 5.1 fold, 5.1 matrix and master gain
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <atomic>
#include <mutex>

#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(audio_mute_unfocused, false, "Audio",
                    "Mute audio output while the game's window is in the background (without the "
                    "keyboard focus). The game itself keeps running");

namespace rex::audio {
namespace {

// One output device exists, so the mix parameters are process state. The
// reader is the SDL device callback, which runs every 5.33 ms, so a plain
// mutex costs nothing and avoids a torn read across the four weights.
std::mutex g_mutex;
StereoFold g_fold = {};
SurroundMix g_mix = {};
float g_gain = 1.0f;
std::atomic<bool> g_window_focused{true};

}  // namespace

void SetOutputMix(const OutputMix& mix) {
  std::lock_guard lock(g_mutex);
  g_fold = mix.stereo;
  g_mix = mix.surround;
  g_gain = mix.gain;
}

bool TryGetOutputMix(OutputMix& snapshot) {
  std::unique_lock lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return false;
  }
  snapshot = {g_fold, g_mix, g_gain};
  return true;
}

void SetStereoFold(const StereoFold& fold) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_fold = fold;
}

StereoFold GetStereoFold() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_fold;
}

void SetSurroundMix(const SurroundMix& mix) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_mix = mix;
}

SurroundMix GetSurroundMix() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_mix;
}

void SetOutputGain(float linear) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_gain = linear;
}

float GetOutputGain() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_gain;
}

void SetOutputWindowFocused(bool focused) {
  g_window_focused.store(focused, std::memory_order_relaxed);
}

bool IsOutputMuted() {
  return REXCVAR_GET(audio_mute) ||
         (REXCVAR_GET(audio_mute_unfocused) && !g_window_focused.load(std::memory_order_relaxed));
}

}  // namespace rex::audio
