/**
 * @file        audio/audio_callback_pacer_test.cpp
 * @brief       Pacing of the guest audio callbacks: spread bursts, low water, generations
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <chrono>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <audio/audio_callback_pacer.h>

namespace {

using Pacer = rex::audio::AudioCallbackPacer<2>;
using Clock = Pacer::Clock;
using std::chrono::microseconds;
using std::chrono::milliseconds;

// Runs the worker's decision for client 0 every 100 us for `span`, with the driver reporting
// `depth` queued frames, and returns the times the callback ran.
std::vector<Clock::duration> Drive(Pacer& pacer, Clock::time_point start, Clock::duration span,
                                   int32_t depth, uint32_t low_water) {
  std::vector<Clock::duration> calls;
  for (Clock::time_point now = start; now < start + span; now += microseconds(100)) {
    if (pacer.Due(0, 1, depth, low_water, now)) {
      pacer.Dispatched(0, now);
      calls.push_back(now - start);
    }
  }
  return calls;
}

}  // namespace

TEST_CASE("A burst of device frames is asked for one per pace", "[audio][pacer]") {
  Pacer pacer;
  const Clock::time_point start{};
  for (int i = 0; i < 4; ++i) {
    pacer.Owe(0, 1, start);
  }
  // Enough frames queued: only the schedule decides.
  const auto calls = Drive(pacer, start, milliseconds(30), 6, 4);
  REQUIRE(calls.size() == 4);
  CHECK(calls[0] == Clock::duration::zero());
  for (size_t i = 1; i < calls.size(); ++i) {
    CHECK(calls[i] - calls[i - 1] == Pacer::kPace);
  }
  CHECK(pacer.owed(0) == 0);
}

TEST_CASE("A low queue asks at once, but a long wait does not become a burst",
          "[audio][pacer]") {
  Pacer pacer;
  const Clock::time_point start{};
  for (int i = 0; i < 3; ++i) {
    pacer.Owe(0, 1, start);
  }
  // Below the low-water mark every owed frame is asked for at once (filling the queue).
  const auto low = Drive(pacer, start, milliseconds(1), 0, 2);
  CHECK(low.size() == 3);

  // A wake 20 ms late catches up one frame, then keeps the minimum gap.
  Pacer late;
  late.Owe(0, 1, start);
  late.Owe(0, 1, start);
  late.Owe(0, 1, start);
  REQUIRE(late.Due(0, 1, 6, 2, start));
  late.Dispatched(0, start);
  const Clock::time_point wake = start + milliseconds(20);
  REQUIRE(late.Due(0, 1, 6, 2, wake));
  late.Dispatched(0, wake);
  CHECK_FALSE(late.Due(0, 1, 6, 2, wake + Pacer::kMinGap - microseconds(1)));
  CHECK(late.Due(0, 1, 6, 2, wake + Pacer::kMinGap));
}

TEST_CASE("A slot registered anew starts with nothing owed", "[audio][pacer]") {
  Pacer pacer;
  const Clock::time_point start{};
  pacer.Owe(0, 1, start);
  pacer.Owe(0, 1, start);
  pacer.Owe(1, 1, start);
  // Client 0's slot was unregistered and registered again (generation 2).
  CHECK_FALSE(pacer.Due(0, 2, 6, 2, start));
  CHECK(pacer.owed(0) == 0);
  pacer.Owe(0, 2, start);
  CHECK(pacer.owed(0) == 1);
  CHECK(pacer.owed(1) == 1);
  pacer.Drop(1);
  CHECK(pacer.owed(1) == 0);
}

TEST_CASE("The wait ends when an owed frame falls due", "[audio][pacer]") {
  Pacer pacer;
  const Clock::time_point start{};
  CHECK(pacer.Timeout(start, milliseconds(500)) == milliseconds(500));
  pacer.Owe(0, 1, start);
  pacer.Owe(0, 1, start);
  CHECK(pacer.Timeout(start, milliseconds(500)) == milliseconds(0));
  REQUIRE(pacer.Due(0, 1, 6, 2, start));
  pacer.Dispatched(0, start);
  // 4.8 ms ahead, rounded up to whole milliseconds.
  CHECK(pacer.Timeout(start, milliseconds(500)) == milliseconds(5));
  // After a pause nothing is caught up: the next frame is due at once.
  pacer.Restart(start + milliseconds(1));
  CHECK(pacer.Timeout(start + milliseconds(1), milliseconds(500)) == milliseconds(0));
}

TEST_CASE("The low-water mark follows the device buffer within the queue", "[audio][pacer]") {
  CHECK(Pacer::LowWater(8, 0) == 2);   // the driver cannot say
  CHECK(Pacer::LowWater(8, 1) == 2);   // a one-frame device period
  CHECK(Pacer::LowWater(8, 4) == 4);   // SDL's default 1024 samples
  CHECK(Pacer::LowWater(8, 8) == 2);   // no room above the device's buffer
  CHECK(Pacer::LowWater(16, 8) == 8);  // a larger audio_maxqframes
}
