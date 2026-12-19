/**
 * @file        graphics/readback_slot_test.cpp
 * @brief       Resolve readback validity and fast/some fallback policy.
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/readback_slot.h>

using namespace rex::graphics;

TEST_CASE("Delayed resolve reads need actual whole data", "[graphics][readback]") {
  constexpr uint32_t length = 4096;
  ReadbackSlotView slot{true, false, 8192, length, 5};
  CHECK(PlanResolveReadback(ReadbackResolveMode::kFast, slot, length, 0) ==
        ResolveReadbackSource::kPrevious);
  CHECK(PlanResolveReadback(ReadbackResolveMode::kFull, slot, length, 0) ==
        ResolveReadbackSource::kCurrent);
  CHECK(PlanResolveReadback(ReadbackResolveMode::kSome, slot, length, 0) ==
        ResolveReadbackSource::kCurrent);
  CHECK(PlanResolveReadback(ReadbackResolveMode::kSome, slot, length, length) ==
        ResolveReadbackSource::kSkip);
  CHECK(PlanResolveReadback(ReadbackResolveMode::kFast, slot, length + 4, length) ==
        ResolveReadbackSource::kCurrent);
  slot.partial = true;
  CHECK(PlanResolveReadback(ReadbackResolveMode::kFast, slot, length, length) ==
        ResolveReadbackSource::kCurrent);
  CHECK(PlanResolveReadback(ReadbackResolveMode::kSome, slot, length, length) ==
        ResolveReadbackSource::kCurrent);
  slot.partial = false;
  slot.submission = 0;
  CHECK_FALSE(slot.HasWholeData(length));
  slot.submission = 5;
  slot.mapped = false;
  CHECK_FALSE(slot.HasWholeData(length));
  slot.mapped = true;
  slot.capacity = length - 4;
  CHECK_FALSE(slot.HasWholeData(length));
}
