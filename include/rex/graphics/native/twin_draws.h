// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/graphics/native/command_recorder.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics {
class SharedMemory;
}

namespace rex::graphics::native {

class Submitter;

// Twin draw culling (native_twin_draw_culling). Deferred renderers draw the
// same meshes again in a later pass (a second G-buffer or lighting pass),
// against the same depth. If an earlier draw of the same geometry passed no
// sample, the later one cannot pass any either while:
// - the geometry is identical: the guest vertex shader's position computation
//   (Shader::PositionSlice, else the whole shader), the position-relevant
//   part of its translation, the constants and fetch constants it reads,
//   indices, primitive state, viewport, scissor, depth bias and the pixel
//   shader's depth computation (shader polygon offset), and no guest memory
//   the draw reads has changed in between (SharedMemory's global watch);
// - the depth target is the same and has only received depth-tested writes
//   that can only increase reversed depth (EdramTarget's
//   depth_lower_bound_version unchanged);
// - the earlier draw rejected samples by depth only (no kill, alpha test or
//   alpha to coverage, a full sample mask, stencil passing always) and the
//   later draw's test is at least as strict, with its stencil keeping the
//   value on both kinds of failure (so a skipped draw changes nothing).
// Earlier draws are counted in groups by one occlusion query each (on Intel
// iGPUs a query costs about as much as a small draw, so only draws whose
// signature had a twin in the previous frame are grouped, and grouping pauses
// itself when the skipped draws don't pay for the queries). The later draw
// runs under conditional rendering on its group's result, copied before its
// render pass (hoisted, the render pass stays open). Nothing is read back on
// the CPU for drawing; any doubt draws as usual.
// The signature is computed for every eligible draw only in a learning frame
// (one in kLearnFrames); in the others, only for the geometry keys (vertex
// shader position, indices, depth target) that had a twin in the last
// learning frame.
class TwinDraws {
 public:
  TwinDraws() = default;
  TwinDraws(const TwinDraws&) = delete;
  TwinDraws& operator=(const TwinDraws&) = delete;
  ~TwinDraws();

  bool Initialize(Submitter& submitter, SharedMemory& shared_memory);
  void Shutdown();
  bool initialized() const { return query_pool_ != VK_NULL_HANDLE; }

  // Whether to compute the signature of a draw with this geometry key.
  bool WantsSignature(uint64_t geometry_key) const {
    return learning_ || learned_.count(geometry_key) != 0;
  }

  struct DrawKey {
    // Cheap: the vertex shader's position identity, indices, depth target.
    uint64_t geometry_key = 0;
    // Geometry, rasterization and depth value identity (see above).
    uint64_t signature = 0;
    const void* depth_target = nullptr;
    uint64_t depth_target_id = 0;
    uint64_t depth_lower_bound_version = 0;
    // VkCompareOp: VK_COMPARE_OP_GREATER or VK_COMPARE_OP_GREATER_OR_EQUAL.
    uint32_t depth_compare = 0;
    // Guest memory the draw reads its vertices and indices from.
    const std::pair<uint32_t, uint32_t>* ranges = nullptr;
    size_t range_count = 0;
  };
  struct Predicate {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
  };
  // In the draws' render pass, before the draw command. A target draw gets a
  // predicate to draw under (conditional rendering), or none; a source draw
  // may open a group query in `command_buffer`. queries_allowed: no other
  // occlusion query is or will be active for this draw.
  Predicate BeforeDraw(const DrawKey& key, bool source, bool target, bool queries_allowed,
                       uint32_t group_size, CommandRecorder& command_buffer);
  // After the draw command: ends a full group.
  void AfterDraw(CommandRecorder& command_buffer);
  // In the draws' render pass: ends the open group (before the render pass
  // ends, or before another occlusion query begins).
  void CloseGroup(CommandRecorder& command_buffer);
  bool group_open() const { return group_open_; }
  // At the end of a guest frame (no group open): its last submission.
  void EndFrame(uint64_t frame_end_submission);

  struct Stats {
    // Draws whose signature was computed.
    uint64_t signatures = 0;
    uint64_t learning_frames = 0;
    uint64_t sources = 0;
    uint64_t matched = 0;
    uint64_t groups = 0;
    uint64_t predicated = 0;
    // From frames completed on the GPU (read when their slot is reused).
    uint64_t checked_groups = 0;
    uint64_t zero_groups = 0;
    uint64_t skipped = 0;
    uint64_t paused_frames = 0;
    // Target draws of learning frames not matched though a source draw of the
    // same geometry key came before: by the first difference found.
    uint64_t miss_signature = 0;
    uint64_t miss_depth_target = 0;
    uint64_t miss_depth_version = 0;
    uint64_t miss_compare = 0;
    uint64_t miss_memory = 0;
  };
  Stats TakeStats() {
    Stats stats = stats_;
    stats_ = {};
    return stats;
  }

 private:
  static constexpr uint32_t kSlots = 4;
  static constexpr uint32_t kGroupsPerSlot = 1024;
  static constexpr uint32_t kMaxRanges = 6;
  static constexpr uint32_t kLearnFrames = 32;

  struct Record {
    int32_t group = -1;
    const void* depth_target = nullptr;
    uint64_t depth_target_id = 0;
    uint64_t depth_lower_bound_version = 0;
    uint32_t depth_compare = 0;
    uint32_t memory_serial = 0;
    uint32_t range_count = 0;
    std::array<std::pair<uint32_t, uint32_t>, kMaxRanges> ranges{};
  };
  struct Slot {
    uint32_t groups = 0;
    // Groups ended, and the render pass each ended in.
    uint32_t ended = 0;
    uint32_t copied = 0;
    std::vector<uint64_t> end_render_pass;
    std::vector<uint32_t> predicated;
    bool reset = false;
    uint64_t submission = 0;
  };

  static void MemoryInvalidated(const std::unique_lock<std::recursive_mutex>& global_lock,
                                void* context, uint32_t address_first, uint32_t address_last,
                                bool invalidated_by_gpu);
  bool MemoryUnchangedSince(const Record& record);
  bool CopyEnded(Slot& slot, uint32_t group);
  void ReadCompletedSlot(Slot& slot, uint32_t slot_index);

  Submitter* submitter_ = nullptr;
  SharedMemory* shared_memory_ = nullptr;
  void* memory_watch_ = nullptr;
  VkQueryPool query_pool_ = VK_NULL_HANDLE;
  VkBuffer predicate_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory predicate_memory_ = VK_NULL_HANDLE;

  std::array<Slot, kSlots> slots_{};
  uint32_t slot_ = 0;
  bool group_open_ = false;
  uint32_t group_members_ = 0;

  std::unordered_map<uint64_t, Record> records_;
  std::unordered_set<uint64_t> matched_now_;
  std::unordered_set<uint64_t> matched_previous_;

  // Learning frames: every eligible draw's signature is computed. Geometry
  // keys with a twin in the last learning frame, those of this frame's
  // sources (for the miss statistics), and those matched in this one.
  bool learning_ = true;
  uint32_t frames_to_learning_ = 0;
  std::unordered_set<uint64_t> learned_;
  std::unordered_set<uint64_t> learning_sources_;
  std::unordered_set<uint64_t> learning_matched_;

  // Guest memory invalidated this frame (SharedMemory's global watch, any
  // thread).
  std::mutex memory_mutex_;
  std::vector<std::pair<uint32_t, uint32_t>> invalidated_;
  bool invalidated_overflow_ = false;

  // Grouping pays off: the skipped draws of the frames checked in a window
  // against the queries they took. Paused for a while when it doesn't.
  uint64_t window_groups_ = 0;
  uint64_t window_skipped_ = 0;
  uint32_t window_frames_ = 0;
  uint32_t paused_frames_left_ = 0;

  Stats stats_;
};

}  // namespace rex::graphics::native
