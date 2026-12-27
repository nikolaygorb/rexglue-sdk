/**
 * @file        kernel/audio_ducker_test.cpp
 * @brief       Tests for the ducker settings titles read (XAudioGetDucker*)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <rex/hook.h>
#include <rex/kernel/xboxkrnl/audio.h>
#include <rex/types.h>

namespace rex::kernel::xboxkrnl {
u32 XAudioEnableDucker_entry(u32 enable);
u32 XAudioIsDuckerEnabled_entry();
f32 XAudioGetDuckerLevel_entry();
u32 XAudioSetDuckerLevel_entry(f32 value);
f32 XAudioGetDuckerThreshold_entry();
u32 XAudioSetDuckerThreshold_entry(f32 value);
f32 XAudioGetDuckerAttackTime_entry();
u32 XAudioSetDuckerAttackTime_entry(f32 value);
f32 XAudioGetDuckerReleaseTime_entry();
u32 XAudioSetDuckerReleaseTime_entry(f32 value);
f32 XAudioGetDuckerHoldTime_entry();
u32 XAudioSetDuckerHoldTime_entry(f32 value);
}  // namespace rex::kernel::xboxkrnl

using namespace rex::kernel::xboxkrnl;

namespace {

// As a title calls it: f1 holds a value of its own before the call.
template <auto Function>
double Get() {
  PPCContext ctx{};
  ctx.f1.f64 = -123.0;
  ctx.r3.u64 = 0x55;
  rex::ppc::HostToGuestFunction<Function>(ctx, nullptr);
  // The result is in f1 only.
  CHECK(ctx.r3.u64 == 0x55);
  return ctx.f1.f64;
}

template <auto Function>
uint32_t Set(double value) {
  PPCContext ctx{};
  ctx.r3.u64 = 0x55;
  ctx.f1.f64 = value;
  rex::ppc::HostToGuestFunction<Function>(ctx, nullptr);
  return ctx.r3.u32;
}

}  // namespace

TEST_CASE("A title that set nothing never ducks its sound", "[kernel][audio]") {
  const DuckerSettings defaults;
  CHECK_FALSE(defaults.enabled.load());
  // Whatever scale the title measures its channels in: 1.0, 16-bit or 24-bit samples.
  const float threshold = defaults.threshold.load();
  for (float level : {0.0f, 1.0f, 32768.0f, 8388608.0f}) {
    CHECK_FALSE(level >= threshold);
  }
  // Applied all the same, the level leaves the sound as it is.
  CHECK(defaults.level.load() == 1.0f);
  // Divided by in titles.
  CHECK(defaults.attack_time.load() > 0.0f);
  CHECK(defaults.release_time.load() > 0.0f);
  CHECK(defaults.hold_time.load() > 0.0f);
}

TEST_CASE("Ducker settings are passed in f1 and read back as set", "[kernel][audio]") {
  const DuckerSettings defaults;
  CHECK(Get<XAudioGetDuckerLevel_entry>() == 1.0);
  CHECK(Get<XAudioGetDuckerThreshold_entry>() == double(defaults.threshold.load()));

  // Different values, so that no two settings share storage.
  CHECK(Set<XAudioSetDuckerLevel_entry>(0.25) == 0);
  CHECK(Set<XAudioSetDuckerThreshold_entry>(0.5) == 0);
  CHECK(Set<XAudioSetDuckerAttackTime_entry>(2.0) == 0);
  CHECK(Set<XAudioSetDuckerReleaseTime_entry>(3.0) == 0);
  CHECK(Set<XAudioSetDuckerHoldTime_entry>(4.0) == 0);
  CHECK(Get<XAudioGetDuckerLevel_entry>() == 0.25);
  CHECK(Get<XAudioGetDuckerThreshold_entry>() == 0.5);
  CHECK(Get<XAudioGetDuckerAttackTime_entry>() == 2.0);
  CHECK(Get<XAudioGetDuckerReleaseTime_entry>() == 3.0);
  CHECK(Get<XAudioGetDuckerHoldTime_entry>() == 4.0);

  // The settings are the process's: put back for the other tests.
  XAudioSetDuckerLevel_entry(defaults.level.load());
  XAudioSetDuckerThreshold_entry(defaults.threshold.load());
  XAudioSetDuckerAttackTime_entry(defaults.attack_time.load());
  XAudioSetDuckerReleaseTime_entry(defaults.release_time.load());
  XAudioSetDuckerHoldTime_entry(defaults.hold_time.load());
}

TEST_CASE("The ducker reports what the title switched", "[kernel][audio]") {
  CHECK(XAudioIsDuckerEnabled_entry() == 0);
  CHECK(XAudioEnableDucker_entry(1) == 0);
  CHECK(XAudioIsDuckerEnabled_entry() == 1);
  CHECK(XAudioEnableDucker_entry(0) == 0);
  CHECK(XAudioIsDuckerEnabled_entry() == 0);
}
