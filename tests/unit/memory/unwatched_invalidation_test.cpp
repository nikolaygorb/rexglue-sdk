/**
 * @file        memory/unwatched_invalidation_test.cpp
 * @brief       Physical heap Protect/Release raise invalidation callbacks without a watch
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include <rex/system/xmemory.h>

#include "test_memory.h"

namespace {

struct Invalidation {
  uint32_t start;
  uint32_t length;
};

std::pair<uint32_t, uint32_t> RecordInvalidation(void* context, uint32_t physical_address_start,
                                                 uint32_t length, bool /*exact_range*/) {
  static_cast<std::vector<Invalidation>*>(context)->push_back({physical_address_start, length});
  return {0, UINT32_MAX};
}

bool Covers(const std::vector<Invalidation>& calls, uint32_t start, uint32_t length) {
  for (const Invalidation& call : calls) {
    if (call.start <= start && uint64_t(call.start) + call.length >= uint64_t(start) + length) {
      return true;
    }
  }
  return false;
}

struct ReleaseProbe {
  rex::memory::PhysicalHeap* heap;
  rex::memory::VirtualHeap* parent;
  uint32_t address;
  uint32_t size;
  bool parent_reserved = false;
  bool parent_committed = false;
  bool allocation_succeeded = false;
  uint32_t calls = 0;
};

std::pair<uint32_t, uint32_t> ProbeRelease(void* context, uint32_t physical_address,
                                           uint32_t length, bool) {
  auto& probe = *static_cast<ReleaseProbe*>(context);
  const uint32_t allocation_physical = probe.heap->GetPhysicalAddress(probe.address);
  if (physical_address > allocation_physical ||
      uint64_t(physical_address) + length <= allocation_physical) {
    return {0, UINT32_MAX};
  }
  ++probe.calls;
  rex::memory::HeapAllocationInfo info{};
  probe.parent_reserved = probe.parent->QueryRegionInfo(allocation_physical, &info) && info.state;
  probe.parent_committed = (info.state & rex::memory::kMemoryAllocationCommit) != 0;
  // The range must remain unavailable until the invalidation and release of
  // the old physical view are complete. A reservation alone avoids emitting
  // an allocation invalidation recursively from this callback.
  uint32_t new_address = 0;
  probe.allocation_succeeded = probe.heap->AllocRange(
      probe.address, probe.address + probe.size - 1, probe.size, probe.heap->page_size(),
      rex::memory::kMemoryAllocationReserve, rex::memory::kMemoryProtectRead, true, &new_address);
  return {physical_address, length};
}

}  // namespace

TEST_CASE("Physical heap invalidates unwatched ranges made writable or freed",
          "[memory][physical]") {
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000));
  REQUIRE(heap != nullptr);

  std::vector<Invalidation> calls;
  void* handle = memory.RegisterPhysicalMemoryInvalidationCallback(RecordInvalidation, &calls);

  // Read-only, and nothing ever enabled access callbacks on it: no watch is
  // armed, as for a buffer the GPU read while the guest kept it read-only.
  constexpr uint32_t kSize = 0x10000;
  uint32_t addr = 0;
  REQUIRE(heap->Alloc(kSize, kSize,
                      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
                      rex::memory::kMemoryProtectRead, false, &addr));
  const uint32_t physical = addr - 0xA0000000;
  calls.clear();

  SECTION("Making the range writable announces a write") {
    REQUIRE(heap->Protect(addr, kSize,
                          rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite));
    CHECK(Covers(calls, physical, kSize));
  }

  SECTION("Marking the range read-only does not") {
    REQUIRE(heap->Protect(addr, kSize, rex::memory::kMemoryProtectRead));
    CHECK(calls.empty());
  }

  calls.clear();
  heap->Release(addr, nullptr);
  CHECK(Covers(calls, physical, kSize));

  memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
}

TEST_CASE("Physical release retains ownership during invalidation", "[memory][physical][heap]") {
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = static_cast<rex::memory::PhysicalHeap*>(memory.LookupHeapByType(true, 4096));
  REQUIRE(heap != nullptr);
  constexpr uint32_t kSize = 0x10000;
  constexpr uint32_t kAllocation = rex::memory::kMemoryAllocationReserve |
                                   rex::memory::kMemoryAllocationCommit;
  constexpr uint32_t kProtect = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
  uint32_t address = 0;
  REQUIRE(heap->Alloc(kSize, heap->page_size(), kAllocation, kProtect, true, &address));
  ReleaseProbe probe{heap, memory.GetPhysicalHeap(), address, kSize};
  void* callback = memory.RegisterPhysicalMemoryInvalidationCallback(ProbeRelease, &probe);
  uint32_t released_size = 0;
  const bool released = heap->Release(address, &released_size);
  memory.UnregisterPhysicalMemoryInvalidationCallback(callback);

  REQUIRE(released);
  CHECK(released_size == kSize);
  CHECK(probe.calls == 1);
  CHECK(probe.parent_reserved);
  CHECK(probe.parent_committed);
  CHECK_FALSE(probe.allocation_succeeded);
  CHECK(heap->IsRangeUnallocated(address, kSize));
  CHECK(memory.GetPhysicalHeap()->IsRangeUnallocated(heap->GetPhysicalAddress(address), kSize));
  CHECK_FALSE(heap->Release(address));

  uint32_t reused = 0;
  REQUIRE(heap->AllocRange(address, address + kSize - 1, kSize, heap->page_size(), kAllocation,
                          kProtect, true, &reused));
  CHECK(reused == address);
  rex::memory::HeapAllocationInfo info{};
  REQUIRE(heap->QueryRegionInfo(reused, &info));
  CHECK((info.state & rex::memory::kMemoryAllocationCommit) != 0);
  CHECK(heap->Release(reused));
}

TEST_CASE("Physical decommit invalidates before both views lose committed state",
          "[memory][physical][heap]") {
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = static_cast<rex::memory::PhysicalHeap*>(memory.LookupHeapByType(true, 65536));
  constexpr uint32_t kSize = 0x10000;
  constexpr uint32_t kAllocation = rex::memory::kMemoryAllocationReserve |
                                   rex::memory::kMemoryAllocationCommit;
  constexpr uint32_t kProtect = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
  uint32_t address = 0;
  REQUIRE(heap->Alloc(kSize, kSize, kAllocation, kProtect, true, &address));
  ReleaseProbe probe{heap, memory.GetPhysicalHeap(), address, kSize};
  void* callback = memory.RegisterPhysicalMemoryInvalidationCallback(ProbeRelease, &probe);
  const bool decommitted = heap->Decommit(address, kSize);
  memory.UnregisterPhysicalMemoryInvalidationCallback(callback);
  REQUIRE(decommitted);
  CHECK(probe.parent_committed);
  CHECK_FALSE(probe.allocation_succeeded);
  rex::memory::HeapAllocationInfo view{}, parent{};
  REQUIRE(heap->QueryRegionInfo(address, &view));
  REQUIRE(memory.GetPhysicalHeap()->QueryRegionInfo(heap->GetPhysicalAddress(address), &parent));
  CHECK(view.state == rex::memory::kMemoryAllocationReserve);
  CHECK(parent.state == rex::memory::kMemoryAllocationReserve);
  CHECK(heap->Release(address));
}

TEST_CASE("Physical heap aliases can allocate and release concurrently",
          "[memory][physical][heap]") {
  auto& memory = rex::testing::GetTestMemory();
  auto* first = static_cast<rex::memory::PhysicalHeap*>(memory.LookupHeapByType(true, 4096));
  auto* second = static_cast<rex::memory::PhysicalHeap*>(memory.LookupHeapByType(true, 65536));
  REQUIRE(first != nullptr);
  REQUIRE(second != nullptr);
  constexpr uint32_t kSize = 0x10000;
  constexpr uint32_t kAllocation = rex::memory::kMemoryAllocationReserve |
                                   rex::memory::kMemoryAllocationCommit;
  constexpr uint32_t kProtect = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
  auto exercise = [&](rex::memory::PhysicalHeap* heap) {
    for (int i = 0; i < 32; ++i) {
      uint32_t address = 0;
      if (!heap->Alloc(kSize, kSize, kAllocation, kProtect, true, &address)) {
        return false;
      }
      rex::memory::HeapAllocationInfo view{}, parent{};
      const uint32_t physical = heap->GetPhysicalAddress(address);
      const bool valid = heap->QueryRegionInfo(address, &view) &&
                         memory.GetPhysicalHeap()->QueryRegionInfo(physical, &parent) &&
                         (view.state & rex::memory::kMemoryAllocationCommit) &&
                         (parent.state & rex::memory::kMemoryAllocationCommit) &&
                         view.allocation_size == kSize && parent.allocation_size == kSize;
      if (!heap->Release(address) || !valid) {
        return false;
      }
    }
    return true;
  };
  bool result_first = false, result_second = false;
  std::thread a([&] { result_first = exercise(first); });
  std::thread b([&] { result_second = exercise(second); });
  a.join();
  b.join();
  CHECK(result_first);
  CHECK(result_second);
}
