/**
 * @file        core/guest_tick_accumulator_test.cpp
 * @brief       Tests that the guest clock only moves forwards and keeps the conversion remainder
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/chrono/clock.h>
#include <rex/chrono/guest_tick_accumulator.h>

using rex::chrono::Clock;
using rex::chrono::GuestTickAccumulator;
using rex::chrono::GuestTickEpoch;

TEST_CASE("An older host reading doesn't count an interval twice", "[core][chrono]") {
  GuestTickAccumulator ticks{1000};
  CHECK(ticks.Advance(1100, 1, 1) == 100);
  // A thread that read 1050 before the lock, after another thread counted 1100.
  CHECK(ticks.Advance(1050, 1, 1) == 100);
  // The stretch 1050-1100 was counted twice before (100 + 0 + 100 = 200 at 1200).
  CHECK(ticks.Advance(1200, 1, 1) == 200);
}

TEST_CASE("The conversion remainder is carried into the next update", "[core][chrono]") {
  // 50 MHz guest from a 10 MHz host counter: 5 / 1 is exact; 50 MHz from 3 MHz
  // is 50 / 3, so 1 host tick is 16.67 guest ticks.
  GuestTickAccumulator ticks{0};
  for (uint64_t host = 1; host <= 3000; ++host) {
    ticks.Advance(host, 50, 3);
  }
  // Dropping the remainder gave 16 a tick: 48,000.
  CHECK(ticks.guest_ticks == 50000);
  CHECK(ticks.remainder == 0);
}

TEST_CASE("The same reading leaves the clock as it is", "[core][chrono]") {
  GuestTickAccumulator ticks{10};
  CHECK(ticks.Advance(20, 7, 2) == 35);
  CHECK(ticks.Advance(20, 7, 2) == 35);
  CHECK(ticks.remainder == 0);
  CHECK(ticks.Advance(21, 7, 2) == 38);
  CHECK(ticks.remainder == 1);
}

TEST_CASE("The epoch gives the accumulator's count for every newer reading", "[core][chrono]") {
  GuestTickAccumulator ticks{1000};
  GuestTickEpoch epoch{1000, 0, 50, 3};
  for (uint64_t host = 1000; host <= 5000; host += 7) {
    REQUIRE(epoch.TicksAt(host) == ticks.Advance(host, 50, 3));
  }
}

TEST_CASE("An epoch reading older than its base stays at the base", "[core][chrono]") {
  GuestTickEpoch epoch{1000, 400, 5, 1};
  CHECK(epoch.TicksAt(999) == 400);
  CHECK(epoch.TicksAt(1000) == 400);
  CHECK(epoch.TicksAt(1001) == 405);
}

TEST_CASE("A rebase keeps the time before it at the old ratio", "[core][chrono]") {
  GuestTickEpoch epoch{0, 0, 2, 1};
  epoch.Rebase(100, 1, 2);
  CHECK(epoch.host_base == 100);
  CHECK(epoch.guest_base == 200);
  CHECK(epoch.TicksAt(110) == 205);
  // A rebase at a reading older than the base keeps the base.
  epoch.Rebase(50, 3, 1);
  CHECK(epoch.host_base == 100);
  CHECK(epoch.guest_base == 200);
  CHECK(epoch.TicksAt(110) == 230);
}

TEST_CASE("Long epoch intervals don't overflow the scaling", "[core][chrono]") {
  // Large reduced ratios: the whole interval times the numerator is beyond 64 bits.
  const uint64_t numerator = 999999937;
  const uint64_t denominator = 1000000007;
  GuestTickEpoch epoch{0, 0, numerator, denominator};
  const uint64_t intervals = 1000000;
  CHECK(epoch.TicksAt(denominator * intervals) == numerator * intervals);
  CHECK(epoch.TicksAt(denominator * intervals + denominator / 2) ==
        numerator * intervals + numerator / 2);
}

TEST_CASE("Guest clock readings stay monotonic per thread through ratio changes",
          "[core][chrono]") {
  const double original_scalar = Clock::guest_time_scalar();
  std::atomic<bool> stop{false};
  std::atomic<uint32_t> backwards{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      uint64_t last = Clock::QueryGuestTickCount();
      while (!stop.load(std::memory_order_relaxed)) {
        const uint64_t now = Clock::QueryGuestTickCount();
        if (now < last) {
          backwards.fetch_add(1, std::memory_order_relaxed);
        }
        last = now;
      }
    });
  }
  for (int i = 0; i < 2000; ++i) {
    Clock::set_guest_time_scalar(i & 1 ? 0.5 : 2.0);
  }
  stop = true;
  for (auto& reader : readers) {
    reader.join();
  }
  Clock::set_guest_time_scalar(original_scalar);
  CHECK(backwards.load() == 0);
}
