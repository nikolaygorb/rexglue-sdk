/**
 * @file        audio/audio_callback_pacer.h
 * @brief       Spreads the guest audio callbacks a device's burst asks for (audio_pace_callbacks)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *
 * After springah's rexglue-sdk fork 4518dae (Daytona USA recomp), adapted to the
 * fork's audio worker: per-slot generations instead of the global lock, and the
 * schedule kept apart from the worker so it can be tested on its own.
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace rex::audio {

// Every count the driver releases on a client's semaphore is a frame the device has taken. A
// device that takes several frames at once (SDL's default of 1024 samples is four 256-sample
// frames; Bluetooth and some sound servers take more, whatever the period hint asks) made the
// worker run the guest callback for each of them back to back. A title's mixer is written for
// one call every 5.3 ms, and calls made back to back catch a sound that has just started with
// nothing decoded yet: empty frames, heard as crackle at each new sound.
//
// Here a count only adds to what the client is owed, and the owed frames are asked for one at a
// time, one every kPace (0.9 of a frame, so four frames take 19.2 ms against the 21.3 ms they
// play and the worker still gets ahead of the device). Two rules keep it from making anything
// worse:
//  - never run dry: when the driver has fewer frames queued than the low-water mark, the next
//    one is asked for at once, due or not;
//  - catch up, but not in a burst: the schedule moves on by kPace from where it was, so a wake a
//    millisecond late is made up on the next one (the waits are whole milliseconds), but never
//    to less than kMinGap after this call, so a long wait does not become a run of calls back to
//    back.
template <size_t kClients>
class AudioCallbackPacer {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr Clock::duration kPace = std::chrono::microseconds(4800);
  static constexpr Clock::duration kMinGap = kPace / 2;

  explicit AudioCallbackPacer(bool adaptive = false) : adaptive_(adaptive) {}

  // XMA's guest frame interval is 256/48000 seconds. Use the actual host
  // queue depth as a small correction (up to 1%) when adaptive pacing is on.
  static Clock::duration AdaptiveInterval(int32_t depth, uint32_t lead) {
    constexpr auto nominal = std::chrono::nanoseconds(5333333);
    if (depth < 0 || !lead) {
      return nominal;
    }
    const int64_t error = std::clamp<int64_t>(int64_t(depth) - lead, -int64_t(lead), lead);
    return nominal + nominal * error / (int64_t(lead) * 100);
  }

  // The device's buffer, but at most what can be queued above it: right after the device took
  // its buffer the queue holds no more than queued_frames less that, and a mark above it would
  // ask for every frame at once, as the plain loop does. device_frames 0 = the driver cannot say.
  static uint32_t LowWater(uint32_t queued_frames, uint32_t device_frames) {
    const uint32_t headroom = queued_frames > device_frames ? queued_frames - device_frames : 0;
    return std::max<uint32_t>(2, std::min(device_frames, headroom));
  }

  // A semaphore count for the client in its registration `generation`. A slot registered anew
  // since the last count starts again with nothing owed.
  void Owe(size_t client, uint32_t generation, Clock::time_point now) {
    Sync(client, generation, now);
    ++owed_[client];
  }

  uint32_t owed(size_t client) const { return owed_[client]; }

  // Whether to run the client's callback now. depth is the driver's queued frames, -1 when it
  // cannot say (then only the schedule decides).
  bool Due(size_t client, uint32_t generation, int32_t depth, uint32_t low_water,
           Clock::time_point now, uint32_t lead = 0) {
    Sync(client, generation, now);
    if (!owed_[client]) {
      return false;
    }
    const bool low = depth >= 0 && static_cast<uint32_t>(depth) < low_water;
    pace_[client] = adaptive_ ? AdaptiveInterval(depth, lead) : kPace;
    return low || now >= next_due_[client];
  }

  // The callback ran at `now` (Due said so).
  void Dispatched(size_t client, Clock::time_point now) {
    if (owed_[client]) {
      --owed_[client];
    }
    next_due_[client] = std::max(next_due_[client] + pace_[client], now + kMinGap);
  }

  // The client is gone or has no callback: nothing more is owed to it.
  void Drop(size_t client) { owed_[client] = 0; }

  // After a pause: no catching up on the time spent paused.
  void Restart(Clock::time_point now) { next_due_.fill(now); }

  // How long the worker may wait for a semaphore before an owed frame falls due, in whole
  // milliseconds rounded up, at most `idle`.
  std::chrono::milliseconds Timeout(Clock::time_point now, std::chrono::milliseconds idle) const {
    std::chrono::milliseconds timeout = idle;
    for (size_t i = 0; i < kClients; ++i) {
      if (!owed_[i]) {
        continue;
      }
      const Clock::duration wait = next_due_[i] - now;
      timeout = std::min(timeout, wait <= Clock::duration::zero()
                                      ? std::chrono::milliseconds(0)
                                      : std::chrono::ceil<std::chrono::milliseconds>(wait));
    }
    return timeout;
  }

 private:
  void Sync(size_t client, uint32_t generation, Clock::time_point now) {
    if (generation_[client] != generation) {
      generation_[client] = generation;
      owed_[client] = 0;
      next_due_[client] = now;
    }
  }

  std::array<uint32_t, kClients> owed_ = {};
  std::array<Clock::time_point, kClients> next_due_ = {};
  std::array<uint32_t, kClients> generation_ = {};
  std::array<Clock::duration, kClients> pace_ = {};
  bool adaptive_;
};

}  // namespace rex::audio
