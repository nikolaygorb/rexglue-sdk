/**
 * @file        kernel/mutant_and_wait_test.cpp
 * @brief       NtReleaseMutant's previous count, and the waits for all that
 *              NtWaitForMultipleObjectsEx refuses
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#include <future>

#include <catch2/catch_test_macros.hpp>

#include <rex/kernel/xboxkrnl/wait_rules.h>
#include <rex/kernel/xboxkrnl/host_time_zone.h>
#include <rex/system/mutant_ownership.h>
#include <rex/system/overlapped_requests.h>
#include <rex/system/xobject.h>
#include <rex/system/xevent.h>
#include <rex/system/xtypes.h>
#include <rex/ui/exit_watch.h>

using rex::X_STATUS;  // The X_STATUS_ macros name it unqualified.
using rex::kernel::xboxkrnl::kMaximumWaitObjects;
using rex::kernel::xboxkrnl::WaitAllNamesAnObjectTwice;
using rex::system::MutantOwnership;

TEST_CASE("Guest XConfig time zone derives fixed and recurring DST offsets", "[kernel]") {
  using namespace std::chrono;
  using namespace rex::kernel::xboxkrnl;
  const sys_seconds now = sys_days{2026y / June / 1};
  auto fixed = GuestTimeZoneFromLookup([](sys_seconds) { return LocalTimeInfo{minutes(330), "IST"}; }, now);
  CHECK(fixed.bias == -330);
  CHECK(fixed.daylight_bias == 0);
  CHECK(fixed.standard_name == std::array<uint8_t, 4>{'I','S','T',0});
  const sys_seconds start = sys_days{2026y / March / 29} + hours(1);
  const sys_seconds end = sys_days{2026y / October / 25} + hours(1);
  auto utc = [&](sys_seconds t) {
    return t >= start && t < end ? LocalTimeInfo{minutes(60), "DST"} : LocalTimeInfo{minutes(0), "STD"};
  };
  auto zone = GuestTimeZoneFromLookup(utc, now);
  CHECK(zone.bias == 0);
  CHECK(zone.daylight_bias == -60);
  CHECK(zone.daylight_date == std::array<uint8_t,4>{3,5,0,1});
  CHECK(zone.standard_date == std::array<uint8_t,4>{10,5,0,2});
  const sys_seconds southern_end = sys_days{2026y / April / 4} + hours(16);
  const sys_seconds southern_start = sys_days{2026y / October / 3} + hours(16);
  auto southern = [&](sys_seconds t) {
    return t < southern_end || t >= southern_start ? LocalTimeInfo{minutes(660), "AED"}
                                                  : LocalTimeInfo{minutes(600), "AES"};
  };
  const auto southern_zone = GuestTimeZoneFromLookup(southern, now);
  CHECK(southern_zone.bias == -600);
  CHECK(southern_zone.daylight_bias == -60);
  CHECK(southern_zone.standard_date == std::array<uint8_t,4>{4,1,0,3});
  CHECK(southern_zone.daylight_date == std::array<uint8_t,4>{10,1,0,2});
}

TEST_CASE("Final exit watchdog expires or is cancelled by normal completion", "[kernel]") {
  using namespace std::chrono_literals;
  std::promise<void> fired;
  auto done = fired.get_future();
  {
    rex::ui::ExitWatch watch(10ms, [&] { fired.set_value(); });
    CHECK(done.wait_for(2s) == std::future_status::ready);
  }
  bool unexpected = false;
  {
    rex::ui::ExitWatch watch(5s, [&] { unexpected = true; });
  }
  CHECK_FALSE(unexpected);
}

TEST_CASE("Only the current deferred overlapped request may publish a result", "[kernel]") {
  rex::system::OverlappedRequests requests;
  constexpr uint32_t address = 0x10000;
  auto first = requests.Add(address, 1);
  REQUIRE(first);
  CHECK(requests.Cancel(address) == 1);
  CHECK_FALSE(requests.Claim(address, *first));
  auto second = requests.Add(address, 2);
  auto third = requests.Add(address, 3);
  REQUIRE(second);
  REQUIRE(third);
  CHECK_FALSE(requests.Claim(address, *second));
  REQUIRE(requests.Claim(address, *third));
  CHECK(requests.RunningId(address) == third);
  CHECK_FALSE(requests.Cancel(address));
  CHECK_FALSE(requests.Add(address, 4));
  CHECK_FALSE(requests.Finish(address, *second));
  CHECK(requests.Finish(address, *third));
  CHECK_FALSE(requests.RunningId(address));
  CHECK_FALSE(requests.Finish(address, *third));
  auto queued = requests.Add(address, 5);
  auto running = requests.Add(address + 32, 6);
  REQUIRE(queued);
  REQUIRE(running);
  REQUIRE(requests.Claim(address + 32, *running));
  requests.DiscardQueued();
  CHECK_FALSE(requests.Claim(address, *queued));
  CHECK(requests.Finish(address + 32, *running));
}

TEST_CASE("Guest waits convert absolute deadlines and saturate finite timeouts", "[kernel][wait]") {
  using namespace rex::kernel::xboxkrnl;
  constexpr uint64_t now = 134000000000000000ULL;
  CHECK(WaitTimeoutTicksToMillis(int64_t(now + 250000), now) == 25);
  CHECK(WaitTimeoutTicksToMillis(int64_t(now), now) == 0);
  CHECK(WaitTimeoutTicksToMillis(int64_t(now - 10000), now) == 0);
  CHECK(WaitTimeoutTicksToMillis(-19999, now) == 1);
  CHECK(WaitTimeoutTicksToMillis(std::numeric_limits<int64_t>::min(), now) == kMaximumFiniteWaitMillis);
  CHECK(FiniteWaitMillis(UINT32_MAX) == kMaximumFiniteWaitMillis);
  CHECK(ValidWaitArguments(1, 0));
  CHECK(ValidWaitArguments(64, 1));
  CHECK_FALSE(ValidWaitArguments(0, 0));
  CHECK_FALSE(ValidWaitArguments(65, 1));
  CHECK_FALSE(ValidWaitArguments(1, 2));
}

namespace rex::system {
struct XEventTestAccess {
  static bool HostSignalMirror(const XEvent& event) { return event.host_signaled_; }
};
}  // namespace rex::system

namespace {
// Two threads, as the mutant sees them: only their addresses (writable, so
// the linker can't fold them into one).
int thread_a_object = 1, thread_b_object = 2;
const void* const a = &thread_a_object;
const void* const b = &thread_b_object;
}  // namespace

TEST_CASE("A mutant's previous count is its signal state before the release", "[kernel][mutants]") {
  MutantOwnership mutant;
  mutant.Acquire(a);
  mutant.Acquire(a);
  mutant.Acquire(a);
  CHECK(mutant.depth() == 3);
  // Held three times: -2, then -1, then 0, and the mutant is free.
  CHECK(mutant.Release(a) == -2);
  CHECK(mutant.Release(a) == -1);
  CHECK(mutant.owner() == a);
  CHECK(mutant.Release(a) == 0);
  CHECK(mutant.owner() == nullptr);
  CHECK(mutant.depth() == 0);
}

TEST_CASE("A release by a thread that doesn't own the mutant changes nothing",
          "[kernel][mutants]") {
  MutantOwnership mutant;
  CHECK(mutant.Release(a) == 0);  // Free.
  mutant.Acquire(a);
  CHECK(mutant.Release(b) == 0);
  CHECK(mutant.owner() == a);
  CHECK(mutant.depth() == 1);
  CHECK(mutant.Release(nullptr) == 0);
  CHECK(mutant.depth() == 1);
  // The owner releases; then b acquires it afresh.
  CHECK(mutant.Release(a) == 0);
  mutant.Acquire(b);
  CHECK(mutant.owner() == b);
  CHECK(mutant.depth() == 1);
  CHECK(mutant.Release(b) == 0);
}

TEST_CASE("A wait for all can't name an object twice", "[kernel][wait]") {
  int x = 0, y = 0, z = 0;
  const std::vector<const int*> distinct = {&x, &y, &z};
  const std::vector<const int*> repeated = {&x, &y, &x};
  constexpr uint32_t kWaitAll = 0, kWaitAny = 1;
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(distinct)));
  CHECK(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(repeated)));
  // A wait for any may repeat one.
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAny, std::span<const int* const>(repeated)));
  // Empty and single.
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>()));
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(distinct).first(1)));
}

TEST_CASE("A wait for all compares the objects, not their references", "[kernel][wait]") {
  // Two handles to one object give two references to it.
  auto object = std::make_shared<int>(0);
  auto other = std::make_shared<int>(0);
  const std::vector<std::shared_ptr<int>> by_two_handles = {object, other, object};
  CHECK(WaitAllNamesAnObjectTwice(0, std::span<const std::shared_ptr<int>>(by_two_handles)));
}

TEST_CASE("Multi-object wait limits and status", "[kernel][wait]") {
  CHECK(kMaximumWaitObjects == 64);
  CHECK(X_STATUS_INVALID_PARAMETER_MIX == X_STATUS(0xC0000030));
}

namespace {
// Models an in-place write to the guest dispatch header with a real host
// wait handle. XObject must synchronize it on both handle wait entry points.
class GuestSignalObject final : public rex::system::XObject {
 public:
  GuestSignalObject() : XObject(Type::Event) {}
  bool guest_signaled = false;
  unsigned syncs = 0;

 protected:
  rex::thread::WaitHandle* GetWaitHandle() override { return event_.get(); }
  void SyncFromGuest() override {
    ++syncs;
    if (guest_signaled) {
      event_->Set();
    } else {
      event_->Reset();
    }
  }

 private:
  std::unique_ptr<rex::thread::Event> event_ = rex::thread::Event::CreateManualResetEvent(false);
};
}  // namespace

TEST_CASE("Guest dispatch state is synchronized before waits by handle", "[kernel][wait]") {
  using rex::system::XObject;
  GuestSignalObject first, second;
  uint64_t timeout = 0;
  first.guest_signaled = true;
  CHECK(first.Wait(0, 0, 0, &timeout) == X_STATUS_SUCCESS);
  first.guest_signaled = false;
  CHECK(first.Wait(0, 0, 0, &timeout) == X_STATUS_TIMEOUT);
  second.guest_signaled = true;
  XObject* objects[] = {&first, &second};
  CHECK(XObject::WaitMultiple(2, objects, 1, 0, 0, 0, &timeout) == X_STATUS(1));
  first.guest_signaled = true;
  CHECK(XObject::WaitMultiple(2, objects, 0, 0, 0, 0, &timeout) == X_STATUS_SUCCESS);
  CHECK(first.syncs == 4);
  CHECK(second.syncs == 2);
  first.guest_signaled = false;
  second.guest_signaled = true;
  CHECK(XObject::SignalAndWait(&first, &second, 0, 0, 0, &timeout) == X_STATUS_SUCCESS);
  CHECK(first.syncs == 5);
  CHECK(second.syncs == 3);
}

TEST_CASE("A late auto-reset wait callback preserves a newer signal", "[kernel][wait]") {
  struct TestEvent : rex::system::XEvent {
    TestEvent() : XEvent(nullptr) {}
    using XEvent::WaitCallback;
    using XEvent::GetWaitHandle;
  } event;
  rex::system::X_DISPATCH_HEADER header{};
  header.type = 1;
  event.InitializeNative(&header, &header);
  event.Set(0, false);
  REQUIRE(rex::thread::Wait(event.GetWaitHandle(), false, std::chrono::milliseconds(0)) ==
          rex::thread::WaitResult::kSuccess);
  event.Set(0, false);
  event.WaitCallback();
  CHECK(rex::system::XEventTestAccess::HostSignalMirror(event));
  uint32_t state = 0;
  event.Query(nullptr, &state);
  CHECK(state == 1);
  REQUIRE(rex::thread::Wait(event.GetWaitHandle(), false, std::chrono::milliseconds(0)) ==
          rex::thread::WaitResult::kSuccess);
  event.WaitCallback();
  CHECK_FALSE(rex::system::XEventTestAccess::HostSignalMirror(event));
}
