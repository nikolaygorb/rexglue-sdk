/**
 * @file        audio/audio_health.h
 * @brief       Counters for the audio health log line: queue gaps, guest callback time, XMA opens
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <limits>

namespace rex::audio {

// Lock-free counters added to by the output callback, the audio worker and the
// threads that decode XMA. AudioSystem takes them once per log interval.
class AudioHealth {
 public:
  static constexpr uint32_t kNoQueueSample = std::numeric_limits<uint32_t>::max();

  struct Window {
    // Runs of silence the output spliced in for an empty queue, counted when a
    // run starts; the frames of silence in them; the longest run so far.
    uint32_t gaps = 0;
    uint32_t silent_frames = 0;
    uint32_t longest_gap_frames = 0;
    uint32_t silent_samples = 0;
    uint32_t longest_gap_samples = 0;
    // Fewest frames left in the queue after the output took one.
    uint32_t min_queue = kNoQueueSample;
    // Guest callbacks the worker ran and the slowest of them.
    uint32_t callbacks = 0;
    uint64_t slowest_callback_us = 0;
    // XMA decoders opened (each recycled context did so before the flush).
    uint32_t xma_opens = 0;

    // A window worth a log line: the queue ran dry, or a callback took longer
    // than slow_callback_us.
    bool Notable(uint64_t slow_callback_us) const {
      return gaps > 0 || slowest_callback_us > slow_callback_us;
    }
  };

  // The output spliced in a frame of silence; run is how many it has spliced
  // back to back, this one included.
  void AddSilentFrame(uint32_t run) {
    AddSilentSamples(256, run * 256);
  }

  void AddSilentSamples(uint32_t samples, uint32_t run_samples) {
    if (samples == run_samples) {
      gaps_.fetch_add(1, std::memory_order_relaxed);
    }
    silent_samples_.fetch_add(samples, std::memory_order_relaxed);
    StoreMax(longest_gap_samples_, run_samples);
  }

  // The output took a queued frame and left frames_left behind it.
  void AddQueuedFrame(uint32_t frames_left) { StoreMin(min_queue_, frames_left); }

  void AddCallback(uint64_t duration_us) {
    callbacks_.fetch_add(1, std::memory_order_relaxed);
    StoreMax(slowest_callback_us_, duration_us);
  }

  void AddXmaOpen() { xma_opens_.fetch_add(1, std::memory_order_relaxed); }

  // Returns the counts since the last call and starts a new window.
  Window Take() {
    Window window;
    window.gaps = gaps_.exchange(0, std::memory_order_relaxed);
    window.silent_samples = silent_samples_.exchange(0, std::memory_order_relaxed);
    window.longest_gap_samples = longest_gap_samples_.exchange(0, std::memory_order_relaxed);
    window.silent_frames = window.silent_samples / 256 + (window.silent_samples % 256 != 0);
    window.longest_gap_frames = window.longest_gap_samples / 256 + (window.longest_gap_samples % 256 != 0);
    window.min_queue = min_queue_.exchange(kNoQueueSample, std::memory_order_relaxed);
    window.callbacks = callbacks_.exchange(0, std::memory_order_relaxed);
    window.slowest_callback_us = slowest_callback_us_.exchange(0, std::memory_order_relaxed);
    window.xma_opens = xma_opens_.exchange(0, std::memory_order_relaxed);
    return window;
  }

  // The process's counters.
  static AudioHealth& Get() {
    static AudioHealth health;
    return health;
  }

 private:
  template <typename T>
  static void StoreMax(std::atomic<T>& target, T value) {
    T current = target.load(std::memory_order_relaxed);
    while (current < value &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
  }
  template <typename T>
  static void StoreMin(std::atomic<T>& target, T value) {
    T current = target.load(std::memory_order_relaxed);
    while (current > value &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
  }

  std::atomic<uint32_t> gaps_{0};
  std::atomic<uint32_t> silent_samples_{0};
  std::atomic<uint32_t> longest_gap_samples_{0};
  std::atomic<uint32_t> min_queue_{kNoQueueSample};
  std::atomic<uint32_t> callbacks_{0};
  std::atomic<uint64_t> slowest_callback_us_{0};
  std::atomic<uint32_t> xma_opens_{0};
};

}  // namespace rex::audio
