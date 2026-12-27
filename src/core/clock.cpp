/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>

#include <rex/chrono/clock.h>
#include <rex/chrono/guest_tick_accumulator.h>
#include <rex/cvar.h>
#include <rex/math.h>
#include <rex/thread.h>

#if REX_ARCH_ARM64 && REX_COMPILER_MSVC
#include <intrin.h>
#endif

REXCVAR_DEFINE_BOOL(clock_no_scaling, false, "Clock",
                    "Disable clock scaling (inverted: false = scaling enabled)");

REXCVAR_DEFINE_BOOL(clock_source_raw, false, "Clock", "Use raw clock source without scaling");

namespace rex::chrono {

// Time scalar applied to all time operations.
std::atomic<double> guest_time_scalar_{1.0};
// Tick frequency of guest.
uint64_t guest_tick_frequency_ = Clock::host_tick_frequency_platform();
// Base FILETIME of the guest system from app start.
uint64_t guest_system_time_base_ = Clock::QueryHostSystemTime();
// Combined time and frequency ratio between host and guest.
// Split in numerator (first) and denominator (second).
// Computed by RecomputeGuestTickScalar.
std::pair<uint64_t, uint64_t> guest_tick_ratio_ = std::make_pair(1, 1);

// The scaled guest clock: a GuestTickEpoch published under a sequence counter.
// Readers take no lock and write nothing shared; the sequence is odd while a
// rebase is being written. Only RecomputeGuestTickScalar writes, under
// tick_mutex_, which also guards guest_tick_ratio_.
namespace {
std::atomic<uint32_t> epoch_sequence_{0};
std::atomic<uint64_t> epoch_host_base_{Clock::QueryHostTickCount()};
std::atomic<uint64_t> epoch_guest_base_{0};
std::atomic<uint64_t> epoch_numerator_{1};
std::atomic<uint64_t> epoch_denominator_{1};

GuestTickEpoch LoadEpochRelaxed() {
  GuestTickEpoch epoch;
  epoch.host_base = epoch_host_base_.load(std::memory_order_relaxed);
  epoch.guest_base = epoch_guest_base_.load(std::memory_order_relaxed);
  epoch.numerator = epoch_numerator_.load(std::memory_order_relaxed);
  epoch.denominator = epoch_denominator_.load(std::memory_order_relaxed);
  return epoch;
}

// ARM64 may run a later load ahead of a host tick read, or the read ahead of an
// earlier store (upstream rexglue 37149d6a); x86 keeps that order.
inline void FinishEarlierInstructions() {
#if REX_ARCH_ARM64
#if REX_COMPILER_MSVC
  __isb(_ARM64_BARRIER_SY);
#else
  __asm__ volatile("isb");
#endif
#endif
}
}  // namespace

std::mutex tick_mutex_;

void RecomputeGuestTickScalar() {
  // Create a rational number with numerator (first) and denominator (second)
  auto frac = std::make_pair(guest_tick_frequency_, Clock::QueryHostTickFrequency());
  // Doing it this way ensures we don't mess up our frequency scaling and
  // precisely controls the precision the guest_time_scalar_ can have.
  const double scalar = guest_time_scalar_.load(std::memory_order_relaxed);
  if (scalar > 1.0) {
    frac.first *= static_cast<uint64_t>(scalar * 10.0);
    frac.second *= 10;
  } else {
    frac.first *= 10;
    frac.second *= static_cast<uint64_t>(10.0 / scalar);
  }
  // Keep this a rational calculation and reduce the fraction
  reduce_fraction(frac);

  std::lock_guard<std::mutex> lock(tick_mutex_);
  guest_tick_ratio_ = frac;
  const uint32_t sequence = epoch_sequence_.load(std::memory_order_relaxed);
  epoch_sequence_.store(sequence + 1, std::memory_order_relaxed);
  // The rebase point is read after the sequence turns odd, so no reader can
  // return a later reading of the old epoch than the new base. One tick ahead
  // covers a reader whose host read completed after its sequence check.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  FinishEarlierInstructions();
  GuestTickEpoch epoch = LoadEpochRelaxed();
  epoch.Rebase(Clock::QueryHostTickCount() + 1, frac.first, frac.second);
  epoch_host_base_.store(epoch.host_base, std::memory_order_relaxed);
  epoch_guest_base_.store(epoch.guest_base, std::memory_order_relaxed);
  epoch_numerator_.store(epoch.numerator, std::memory_order_relaxed);
  epoch_denominator_.store(epoch.denominator, std::memory_order_relaxed);
  epoch_sequence_.store(sequence + 2, std::memory_order_release);
}

// Current guest tick count, computed from this thread's own host reading.
uint64_t UpdateGuestClock() {
  if (REXCVAR_GET(clock_no_scaling)) {
    // Nothing to update, calculate on the fly
    return Clock::QueryHostTickCount() * guest_tick_ratio_.first / guest_tick_ratio_.second;
  }

  while (true) {
    const uint32_t sequence = epoch_sequence_.load(std::memory_order_acquire);
    if (sequence & 1) {
      // A rebase is being written (a few stores under tick_mutex_): a spin-wait
      // hint, so a writer preempted meanwhile doesn't have readers burn its core.
      rex::thread::SpinPause(1);
      continue;
    }
    const GuestTickEpoch epoch = LoadEpochRelaxed();
    // Read after the sequence, so it is not older than a base published before.
    const uint64_t host_tick_count = Clock::QueryHostTickCount();
    FinishEarlierInstructions();
    std::atomic_thread_fence(std::memory_order_acquire);
    if (epoch_sequence_.load(std::memory_order_relaxed) == sequence) {
      return epoch.TicksAt(host_tick_count);
    }
  }
}

// Offset of the current guest system file time relative to the guest base time.
inline uint64_t QueryGuestSystemTimeOffset() {
  if (REXCVAR_GET(clock_no_scaling)) {
    return Clock::QueryHostSystemTime() - guest_system_time_base_;
  }

  auto guest_tick_count = UpdateGuestClock();

  uint64_t numerator = 10000000;  // 100ns/10MHz resolution
  uint64_t denominator = guest_tick_frequency_;
  reduce_fraction(numerator, denominator);

  return guest_tick_count * numerator / denominator;
}

uint64_t Clock::QueryHostTickFrequency() {
#if REX_CLOCK_RAW_AVAILABLE
  if (REXCVAR_GET(clock_source_raw)) {
    return host_tick_frequency_raw();
  }
#endif
  return host_tick_frequency_platform();
}
uint64_t Clock::QueryHostTickCount() {
#if REX_CLOCK_RAW_AVAILABLE
  if (REXCVAR_GET(clock_source_raw)) {
    return host_tick_count_raw();
  }
#endif
  return host_tick_count_platform();
}

double Clock::guest_time_scalar() {
  return guest_time_scalar_.load(std::memory_order_relaxed);
}

void Clock::set_guest_time_scalar(double scalar) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return;
  }

  guest_time_scalar_.store(scalar, std::memory_order_relaxed);
  RecomputeGuestTickScalar();
}

std::pair<uint64_t, uint64_t> Clock::guest_tick_ratio() {
  std::lock_guard<std::mutex> lock(tick_mutex_);
  return guest_tick_ratio_;
}

uint64_t Clock::guest_tick_frequency() {
  return guest_tick_frequency_;
}

void Clock::set_guest_tick_frequency(uint64_t frequency) {
  guest_tick_frequency_ = frequency;
  RecomputeGuestTickScalar();
}

uint64_t Clock::guest_system_time_base() {
  return guest_system_time_base_;
}

void Clock::set_guest_system_time_base(uint64_t time_base) {
  guest_system_time_base_ = time_base;
}

uint64_t Clock::QueryGuestTickCount() {
  auto guest_tick_count = UpdateGuestClock();
  return guest_tick_count;
}

uint64_t Clock::QueryGuestSystemTime() {
  if (REXCVAR_GET(clock_no_scaling)) {
    return Clock::QueryHostSystemTime();
  }

  auto guest_system_time_offset = QueryGuestSystemTimeOffset();
  return guest_system_time_base_ + guest_system_time_offset;
}

uint32_t Clock::QueryGuestUptimeMillis() {
  return static_cast<uint32_t>(std::min<uint64_t>(QueryGuestSystemTimeOffset() / 10000,
                                                  std::numeric_limits<uint32_t>::max()));
}

void Clock::SetGuestSystemTime(uint64_t system_time) {
  if (REXCVAR_GET(clock_no_scaling)) {
    // Time is fixed to host time.
    return;
  }

  // Query the filetime offset to calculate a new base time.
  auto guest_system_time_offset = QueryGuestSystemTimeOffset();
  guest_system_time_base_ = system_time - guest_system_time_offset;
}

uint32_t Clock::ScaleGuestDurationMillis(uint32_t guest_ms) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return guest_ms;
  }

  constexpr uint64_t max = std::numeric_limits<uint32_t>::max();

  if (guest_ms >= max) {
    return max;
  } else if (!guest_ms) {
    return 0;
  }
  uint64_t scaled_ms =
      static_cast<uint64_t>((static_cast<uint64_t>(guest_ms) * guest_time_scalar_));
  return static_cast<uint32_t>(std::min(scaled_ms, max));
}

uint64_t Clock::ScaleGuestDurationMicros(uint64_t guest_us) {
  if (REXCVAR_GET(clock_no_scaling) || !guest_us) {
    return guest_us;
  }
  // Half the range, so the double -> integer conversion can't overflow.
  constexpr uint64_t max = std::numeric_limits<uint64_t>::max() / 2;
  const double scaled_us = static_cast<double>(guest_us) * guest_time_scalar_;
  return scaled_us >= static_cast<double>(max) ? max : static_cast<uint64_t>(scaled_us);
}

int64_t Clock::ScaleGuestDurationFileTime(int64_t guest_file_time) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return static_cast<uint64_t>(guest_file_time);
  }

  if (!guest_file_time) {
    return 0;
  } else if (guest_file_time > 0) {
    // Absolute time.
    uint64_t guest_time = Clock::QueryGuestSystemTime();
    int64_t relative_time = guest_file_time - static_cast<int64_t>(guest_time);
    int64_t scaled_time = static_cast<int64_t>(relative_time * guest_time_scalar_);
    return static_cast<int64_t>(guest_time) + scaled_time;
  } else {
    // Relative time.
    uint64_t scaled_file_time =
        static_cast<uint64_t>((static_cast<uint64_t>(guest_file_time) * guest_time_scalar_));
    // TODO(benvanik): check for overflow?
    return scaled_file_time;
  }
}

void Clock::ScaleGuestDurationTimeval(int32_t* tv_sec, int32_t* tv_usec) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return;
  }

  uint64_t scaled_sec = static_cast<uint64_t>(static_cast<uint64_t>(*tv_sec) * guest_time_scalar_);
  uint64_t scaled_usec =
      static_cast<uint64_t>(static_cast<uint64_t>(*tv_usec) * guest_time_scalar_);
  if (scaled_usec > std::numeric_limits<uint32_t>::max()) {
    uint64_t overflow_sec = scaled_usec / 1000000;
    scaled_usec -= overflow_sec * 1000000;
    scaled_sec += overflow_sec;
  }
  *tv_sec = int32_t(scaled_sec);
  *tv_usec = int32_t(scaled_usec);
}

}  // namespace rex::chrono
