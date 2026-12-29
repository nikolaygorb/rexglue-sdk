/**
 * @file        graphics/native_readback_completion_test.cpp
 * @brief       Tests of deferred readback completion
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/readback_completion.h>

TEST_CASE("Readback reuse requires the exact recorded submission to finish", "[graphics][readback]") {
  using rex::graphics::native::AwaitReadbackWrite;
  uint64_t completed = 4;
  auto get = [&] { return completed; };
  CHECK(AwaitReadbackWrite(4, get, [](uint64_t) { return false; }));
  CHECK_FALSE(AwaitReadbackWrite(5, get, [](uint64_t) { return false; }));
  CHECK_FALSE(AwaitReadbackWrite(6, get, [&](uint64_t) { completed = 5; return true; }));
  CHECK(AwaitReadbackWrite(6, get, [&](uint64_t id) { completed = id; return true; }));
}

TEST_CASE("An empty retirement fence cannot publish readback data", "[graphics][readback]") {
  using rex::graphics::native::RecordedReadbackSucceeded;
  CHECK_FALSE(RecordedReadbackSucceeded(0, 0, false));
  CHECK_FALSE(RecordedReadbackSucceeded(7, 6, false));
  CHECK_FALSE(RecordedReadbackSucceeded(7, 7, true));
  CHECK(RecordedReadbackSucceeded(7, 7, false));
}

TEST_CASE("Deferred readback protects only overlapping destination versions",
          "[graphics][native][readback]") {
  using rex::graphics::native::ReadbackRangesOverlap;
  CHECK(ReadbackRangesOverlap(0x1000, 0x3000, 0x2000, 0x1000));
  CHECK(ReadbackRangesOverlap(0x2000, 0x1000, 0x1000, 0x3000));
  CHECK(ReadbackRangesOverlap(0x1000, 0x1000, 0x1FFF, 2));
  CHECK_FALSE(ReadbackRangesOverlap(0x1000, 0x1000, 0x2000, 0x1000));
  CHECK(ReadbackRangesOverlap(0x1000, 0x100, 0x1100, 0x100, 4096));
  CHECK_FALSE(ReadbackRangesOverlap(0x1000, 0x1000, 0x2000, 0x100, 4096));
  CHECK_FALSE(ReadbackRangesOverlap(0x1000, 0, 0x1000, 0x1000));
  CHECK(ReadbackRangesOverlap(0, UINT32_MAX, 0x1FFFFFF0, 16));
}

TEST_CASE("Only the exact staging copy referenced by a job is pinned", "[graphics][native][readback]") {
  using namespace rex::graphics::native;
  const std::vector<std::pair<uint32_t, uint32_t>> ranges{{0x1000, 0x100}, {0x8000, 0x200}};
  CHECK(DeferredReadbackPinned(DeferredReadbackKey(0x1000, 0x100), ranges));
  CHECK(DeferredReadbackPinned(DeferredReadbackKey(0x8000, 0x200), ranges));
  CHECK_FALSE(DeferredReadbackPinned(DeferredReadbackKey(0x1000, 0x200), ranges));
  CHECK_FALSE(DeferredReadbackPinned(DeferredReadbackKey(0x1100, 0x100), ranges));
  CHECK_FALSE(DeferredReadbackPinned(DeferredReadbackKey(0x9000, 0x200), ranges));
}

TEST_CASE("Deferred readback allocation budget includes retired staging",
          "[graphics][native][readback]") {
  using rex::graphics::native::DeferredReadbackBudget;
  DeferredReadbackBudget budget;
  CHECK(budget.CanAllocate(DeferredReadbackBudget::kMaxBytes));
  CHECK_FALSE(budget.CanAllocate(DeferredReadbackBudget::kMaxBytes + 1));
  const uint64_t half = DeferredReadbackBudget::kMaxBytes / 2;
  budget.Allocated(half);
  budget.Allocated(half);
  // Removing a copy from the cache doesn't free its budget until the
  // GPU-safe destruction runs.
  CHECK_FALSE(budget.CanAllocate(1));
  budget.Released(half);
  CHECK(budget.CanAllocate(half));
  budget.Released(half);
  CHECK(budget.bytes == 0);
  CHECK(budget.buffers == 0);
  for (uint32_t i = 0; i < DeferredReadbackBudget::kMaxBuffers; ++i) {
    REQUIRE(budget.CanAllocate(64 * 1024));
    budget.Allocated(64 * 1024);
  }
  CHECK_FALSE(budget.CanAllocate(64 * 1024));
  budget.Released(64 * 1024);
  CHECK(budget.CanAllocate(64 * 1024));
}

namespace {
struct Copy {
  uint64_t submission;
  bool host_visible = false;
};
}  // namespace

TEST_CASE("Deferred readback waits once and invalidates each mapping once", "[graphics][native]") {
  Copy first{3}, last{8}, absent{0};
  std::vector<Copy*> copies{&first, nullptr, &last, &first, &absent};
  std::vector<Copy*> pending;
  uint32_t waits = 0, invalidations = 0;
  auto await = [&](uint64_t submission) {
    CHECK(submission == 8);
    ++waits;
    return true;
  };
  auto invalidate = [&](const std::vector<Copy*>& batch) {
    CHECK(waits == 1);
    REQUIRE(batch.size() == 2);
    CHECK(batch[0] == &first);
    CHECK(batch[1] == &last);
    ++invalidations;
    return true;
  };
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await, invalidate));
  CHECK(waits == 1);
  CHECK(invalidations == 1);
  CHECK(first.host_visible);
  CHECK(last.host_visible);
  CHECK_FALSE(absent.host_visible);

  // The bytes did not change: still await the fence, reuse host visibility.
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await, invalidate));
  CHECK(waits == 2);
  CHECK(invalidations == 1);

  // Another copy, even with the same submission, must invalidate again.
  first.host_visible = false;
  uint32_t reinvalidated = 0;
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await,
                                                      [&](const std::vector<Copy*>& batch) {
                                                        REQUIRE(batch.size() == 1);
                                                        CHECK(batch[0] == &first);
                                                        ++reinvalidated;
                                                        return true;
                                                      }));
  CHECK(reinvalidated == 1);
}

TEST_CASE("Failed deferred completion does not publish host visibility", "[graphics][native]") {
  Copy copy{4};
  std::vector<Copy*> copies{&copy}, pending;
  bool invalidated = false;
  SECTION("Fence failure") {
    CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
        copies, pending, [](uint64_t) { return false; },
        [&](const std::vector<Copy*>&) {
          invalidated = true;
          return true;
        }));
    CHECK_FALSE(invalidated);
  }
  SECTION("Cache invalidation failure") {
    CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
        copies, pending, [](uint64_t) { return true; },
        [](const std::vector<Copy*>&) { return false; }));
  }
  CHECK_FALSE(copy.host_visible);
  CHECK(rex::graphics::native::CompleteDeferredCopies(
      copies, pending, [](uint64_t) { return true; },
      [](const std::vector<Copy*>& batch) { return batch.size() == 1; }));
  CHECK(copy.host_visible);
}

TEST_CASE("Missing deferred copies perform no completion work", "[graphics][native]") {
  Copy absent{0};
  std::vector<Copy*> copies{nullptr, &absent}, pending{&absent};
  CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
      copies, pending,
      [](uint64_t) {
        FAIL("No submission to await");
        return false;
      },
      [](const std::vector<Copy*>&) {
        FAIL("No mapping to invalidate");
        return false;
      }));
  CHECK(pending.empty());
}
