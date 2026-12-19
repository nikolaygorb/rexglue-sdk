/**
 * @file        rex/graphics/readback_slot.h
 * @brief       Readback slot validity and resolve source policy.
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <cstdint>

namespace rex::graphics {

enum class ReadbackResolveMode { kDisabled, kFast, kSome, kFull };

struct ReadbackSlotView {
  bool mapped;
  bool partial;
  uint32_t capacity;
  uint32_t written_size;
  uint64_t submission;

  bool HasWholeData(uint32_t length) const {
    return mapped && !partial && submission && length <= capacity && length <= written_size;
  }
};

enum class ResolveReadbackSource { kSkip, kPrevious, kCurrent };

// Some mode skips a repeat copy only once a guest copy was actually made.
// A fast read of the previous slot still has to wait for its submission.
inline ResolveReadbackSource PlanResolveReadback(ReadbackResolveMode mode,
                                                  const ReadbackSlotView& previous,
                                                  uint32_t length, uint32_t guest_copied_size) {
  if (mode == ReadbackResolveMode::kDisabled) {
    return ResolveReadbackSource::kSkip;
  }
  if (previous.HasWholeData(length)) {
    if (mode == ReadbackResolveMode::kFast) {
      return ResolveReadbackSource::kPrevious;
    }
    if (mode == ReadbackResolveMode::kSome && guest_copied_size >= length) {
      return ResolveReadbackSource::kSkip;
    }
  }
  return ResolveReadbackSource::kCurrent;
}

}  // namespace rex::graphics
