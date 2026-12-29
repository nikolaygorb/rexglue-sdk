/**
 * @brief Deferred readback completion, independent of the graphics API.
 * @license BSD 3-Clause License; see LICENSE in the project root.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace rex::graphics::native {

// Reusing staging storage requires completion of the exact last write, even
// if an await reports success for an older submission.
template <typename Completed, typename Await>
bool AwaitReadbackWrite(uint64_t written, Completed completed, Await await) {
  return written <= completed() || (await(written) && written <= completed());
}

// An empty retirement fence after a failed submit permits reuse but carries
// no valid readback data.
constexpr bool RecordedReadbackSucceeded(uint64_t written, uint64_t completed,
                                         bool submission_failed) {
  return written != 0 && written <= completed && !submission_failed;
}

// Before a later resolve or staging reuse, test the guest byte ranges with
// widened end addresses. The read watch is page-granular, so callers may
// require serialization even for disjoint byte ranges on the same host page.
constexpr bool ReadbackRangesOverlap(uint32_t address, uint32_t length,
                                     uint32_t other_address, uint32_t other_length,
                                     uint32_t granularity = 1) {
  if (!length || !other_length) {
    return false;
  }
  const uint64_t first_page = address / granularity;
  const uint64_t last_page = (uint64_t(address) + length - 1) / granularity;
  const uint64_t other_first_page = other_address / granularity;
  const uint64_t other_last_page = (uint64_t(other_address) + other_length - 1) / granularity;
  return first_page <= other_last_page && other_first_page <= last_page;
}

// GPU readback storage is pinned by an exact destination key. Other copies,
// including copies of different byte ranges on the same host page, can be
// reclaimed independently once their GPU writes are done.
constexpr uint64_t DeferredReadbackKey(uint32_t address, uint32_t length) {
  return (uint64_t(address & 0x1FFFFFFF) << 32) | length;
}

inline bool DeferredReadbackPinned(uint64_t key,
                                  std::span<const std::pair<uint32_t, uint32_t>> ranges) {
  return std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
    return DeferredReadbackKey(range.first, range.second) == key;
  });
}

// Counts actual staging allocations, including retired buffers until their
// deferred GPU destruction has run.
struct DeferredReadbackBudget {
  static constexpr uint64_t kMaxBytes = uint64_t(128) << 20;
  static constexpr uint32_t kMaxBuffers = 256;
  uint64_t bytes = 0;
  uint32_t buffers = 0;

  bool CanAllocate(uint64_t size) const {
    return buffers < kMaxBuffers && bytes <= kMaxBytes && size <= kMaxBytes - bytes;
  }
  void Allocated(uint64_t size) {
    bytes += size;
    ++buffers;
  }
  void Released(uint64_t size) {
    bytes -= size;
    --buffers;
  }
};

// Copy has submission and host_visible fields. Await covers all earlier
// submissions; invalidate makes the listed mappings visible to the CPU.
// The caller resets host_visible whenever it records another write.
// Command processor thread only; nullptr entries preserve failed lookups.
template <typename Copy, typename Await, typename Invalidate>
bool CompleteDeferredCopies(const std::vector<Copy*>& copies, std::vector<Copy*>& pending,
                            Await&& await, Invalidate&& invalidate) {
  pending.clear();
  uint64_t latest = 0;
  for (Copy* copy : copies) {
    if (copy && copy->submission) {
      latest = std::max(latest, copy->submission);
      if (!copy->host_visible && std::find(pending.begin(), pending.end(), copy) == pending.end()) {
        pending.push_back(copy);
      }
    }
  }
  if (!latest || !await(latest)) {
    return false;
  }
  if (!pending.empty() && !invalidate(pending)) {
    return false;
  }
  // Commit visibility only after both operations succeeded. A later request
  // must retry an invalidation that failed, even though its fence completed.
  for (Copy* copy : pending) {
    copy->host_visible = true;
  }
  return true;
}

}  // namespace rex::graphics::native
