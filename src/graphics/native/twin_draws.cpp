// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <rex/graphics/native/twin_draws.h>

#include <algorithm>

#include <rex/graphics/native/submission.h>
#include <rex/graphics/shared_memory.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::native {
namespace util = ui::vulkan::util;
namespace {

// The window of checked frames, and how long grouping pauses when the
// skipped draws (each at least as costly as a query on the iGPUs measured)
// were fewer than kPayoff a query.
constexpr uint32_t kWindowFrames = 16;
constexpr uint64_t kPayoff = 2;
constexpr uint32_t kPauseFrames = 240;
// More invalidations a frame than this: every record is treated as changed.
constexpr size_t kMaxInvalidations = 4096;

bool StrictEnough(uint32_t source_compare, uint32_t target_compare) {
  // Reversed depth: a sample failing GreaterEqual fails Greater too.
  if (source_compare == VK_COMPARE_OP_GREATER_OR_EQUAL) {
    return target_compare == VK_COMPARE_OP_GREATER_OR_EQUAL ||
           target_compare == VK_COMPARE_OP_GREATER;
  }
  return source_compare == VK_COMPARE_OP_GREATER && target_compare == VK_COMPARE_OP_GREATER;
}

}  // namespace

TwinDraws::~TwinDraws() { Shutdown(); }

bool TwinDraws::Initialize(Submitter& submitter, SharedMemory& shared_memory) {
  Shutdown();
  const auto* device = submitter.vulkan_device();
  if (!device->properties().conditionalRendering) {
    return false;
  }
  const auto& dfn = device->functions();
  VkDevice vk_device = device->device();
  VkQueryPoolCreateInfo pool_info = {};
  pool_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
  pool_info.queryType = VK_QUERY_TYPE_OCCLUSION;
  pool_info.queryCount = kSlots * kGroupsPerSlot;
  if (dfn.vkCreateQueryPool(vk_device, &pool_info, nullptr, &query_pool_) != VK_SUCCESS) {
    query_pool_ = VK_NULL_HANDLE;
    return false;
  }
  if (!util::CreateDedicatedAllocationBuffer(
          device, VkDeviceSize(sizeof(uint32_t)) * kSlots * kGroupsPerSlot,
          VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT,
          util::MemoryPurpose::kDeviceLocal, predicate_buffer_, predicate_memory_)) {
    dfn.vkDestroyQueryPool(vk_device, query_pool_, nullptr);
    query_pool_ = VK_NULL_HANDLE;
    predicate_buffer_ = VK_NULL_HANDLE;
    predicate_memory_ = VK_NULL_HANDLE;
    return false;
  }
  submitter_ = &submitter;
  shared_memory_ = &shared_memory;
  memory_watch_ = shared_memory.RegisterGlobalWatch(MemoryInvalidated, this);
  records_.reserve(4096);
  for (Slot& slot : slots_) {
    slot = {};
    slot.end_render_pass.resize(kGroupsPerSlot);
    slot.predicated.resize(kGroupsPerSlot);
  }
  return true;
}

void TwinDraws::Shutdown() {
  if (!submitter_) {
    return;
  }
  if (shared_memory_ && memory_watch_) {
    shared_memory_->UnregisterGlobalWatch(memory_watch_);
  }
  memory_watch_ = nullptr;
  shared_memory_ = nullptr;
  const auto* device = submitter_->vulkan_device();
  const auto& dfn = device->functions();
  VkDevice vk_device = device->device();
  util::DestroyAndNullHandle(dfn.vkDestroyQueryPool, vk_device, query_pool_);
  util::DestroyAndNullHandle(dfn.vkDestroyBuffer, vk_device, predicate_buffer_);
  util::DestroyAndNullHandle(dfn.vkFreeMemory, vk_device, predicate_memory_);
  records_.clear();
  matched_now_.clear();
  matched_previous_.clear();
  learning_ = true;
  frames_to_learning_ = 0;
  learned_.clear();
  learning_sources_.clear();
  learning_matched_.clear();
  group_open_ = false;
  group_members_ = 0;
  submitter_ = nullptr;
}

void TwinDraws::MemoryInvalidated(const std::unique_lock<std::recursive_mutex>& global_lock,
                                  void* context, uint32_t address_first, uint32_t address_last,
                                  bool invalidated_by_gpu) {
  (void)global_lock;
  (void)invalidated_by_gpu;
  auto& self = *static_cast<TwinDraws*>(context);
  std::lock_guard<std::mutex> lock(self.memory_mutex_);
  if (self.invalidated_.size() >= kMaxInvalidations) {
    self.invalidated_overflow_ = true;
    return;
  }
  self.invalidated_.emplace_back(address_first, address_last);
}

bool TwinDraws::MemoryUnchangedSince(const Record& record) {
  std::lock_guard<std::mutex> lock(memory_mutex_);
  if (invalidated_overflow_) {
    return false;
  }
  for (size_t i = record.memory_serial; i < invalidated_.size(); ++i) {
    const auto [first, last] = invalidated_[i];
    for (uint32_t r = 0; r < record.range_count; ++r) {
      const auto [start, length] = record.ranges[r];
      if (!length) {
        continue;
      }
      if (uint64_t(first) < uint64_t(start) + length && last >= start) {
        return false;
      }
    }
  }
  return true;
}

bool TwinDraws::CopyEnded(Slot& slot, uint32_t group) {
  if (group < slot.copied) {
    return true;
  }
  // Every group ended in an earlier render pass than the open one: their
  // queries are over where the open render pass's hoisted commands run.
  const uint64_t render_pass = submitter_->render_pass_serial();
  uint32_t end = slot.copied;
  while (end < slot.ended && slot.end_render_pass[end] != render_pass) {
    ++end;
  }
  if (group >= end) {
    return false;
  }
  CommandRecorder* hoisted = submitter_->BeginBeforeRenderPass(GpuKind::kOther);
  if (!hoisted) {
    return false;
  }
  const uint32_t base = slot_ * kGroupsPerSlot;
  VkBufferMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT | VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = predicate_buffer_;
  barrier.offset = VkDeviceSize(base + slot.copied) * sizeof(uint32_t);
  barrier.size = VkDeviceSize(end - slot.copied) * sizeof(uint32_t);
  hoisted->CmdVkPipelineBarrier(
      VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT | VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
  // 32-bit sample counts (any non-zero value for passed samples), waited for
  // on the GPU.
  hoisted->CmdVkCopyQueryPoolResults(query_pool_, base + slot.copied, end - slot.copied,
                                     predicate_buffer_, barrier.offset, sizeof(uint32_t),
                                     VK_QUERY_RESULT_WAIT_BIT);
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT;
  hoisted->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT, 0, 0, nullptr, 1,
                                &barrier, 0, nullptr);
  submitter_->EndBeforeRenderPass();
  slot.copied = end;
  return true;
}

TwinDraws::Predicate TwinDraws::BeforeDraw(const DrawKey& key, bool source, bool target,
                                           bool queries_allowed, uint32_t group_size,
                                           CommandRecorder& command_buffer) {
  Predicate predicate;
  if (!submitter_) {
    return predicate;
  }
  Slot& slot = slots_[slot_];
  ++stats_.signatures;
  if (target) {
    auto it = records_.find(key.signature);
    bool matched = false;
    if (it == records_.end()) {
      if (learning_ && learning_sources_.count(key.geometry_key)) {
        ++stats_.miss_signature;
      }
    } else {
      const Record& record = it->second;
      if (record.depth_target != key.depth_target ||
          record.depth_target_id != key.depth_target_id) {
        ++stats_.miss_depth_target;
      } else if (record.depth_lower_bound_version != key.depth_lower_bound_version) {
        ++stats_.miss_depth_version;
      } else if (!StrictEnough(record.depth_compare, key.depth_compare)) {
        ++stats_.miss_compare;
      } else if (!MemoryUnchangedSince(record)) {
        ++stats_.miss_memory;
      } else {
        matched = true;
      }
    }
    if (matched) {
      const Record& record = it->second;
      if (learning_) {
        learning_matched_.insert(key.geometry_key);
      }
      if (matched_now_.insert(key.signature).second) {
        ++stats_.matched;
      }
      if (queries_allowed && record.group >= 0 && uint32_t(record.group) < slot.ended &&
          CopyEnded(slot, uint32_t(record.group))) {
        predicate.buffer = predicate_buffer_;
        predicate.offset =
            VkDeviceSize(slot_ * kGroupsPerSlot + uint32_t(record.group)) * sizeof(uint32_t);
        ++slot.predicated[record.group];
        ++stats_.predicated;
      }
    }
  }
  if (!source) {
    return predicate;
  }
  if (learning_) {
    learning_sources_.insert(key.geometry_key);
  }
  Record& record = records_[key.signature];
  record = {};
  record.depth_target = key.depth_target;
  record.depth_target_id = key.depth_target_id;
  record.depth_lower_bound_version = key.depth_lower_bound_version;
  record.depth_compare = key.depth_compare;
  {
    std::lock_guard<std::mutex> lock(memory_mutex_);
    record.memory_serial = uint32_t(invalidated_.size());
  }
  if (key.range_count > kMaxRanges) {
    // Too many to follow: never a twin.
    record.depth_target = nullptr;
  } else {
    record.range_count = uint32_t(key.range_count);
    std::copy_n(key.ranges, key.range_count, record.ranges.begin());
  }
  ++stats_.sources;
  if (!queries_allowed || paused_frames_left_ || !record.depth_target ||
      !matched_previous_.count(key.signature)) {
    return predicate;
  }
  if (!group_open_) {
    if (slot.groups >= kGroupsPerSlot) {
      return predicate;
    }
    if (!slot.reset) {
      // The slot's queries are reset once a frame, before the render pass of
      // its first group (hoisted; the slot was last used kSlots frames ago).
      CommandRecorder* hoisted = submitter_->BeginBeforeRenderPass(GpuKind::kOther);
      if (!hoisted) {
        return predicate;
      }
      hoisted->CmdVkResetQueryPool(query_pool_, slot_ * kGroupsPerSlot, kGroupsPerSlot);
      submitter_->EndBeforeRenderPass();
      slot.reset = true;
    }
    command_buffer.CmdVkBeginQuery(query_pool_, slot_ * kGroupsPerSlot + slot.groups, 0);
    slot.predicated[slot.groups] = 0;
    ++slot.groups;
    ++stats_.groups;
    group_open_ = true;
    group_members_ = 0;
  }
  record.group = int32_t(slot.groups - 1);
  if (++group_members_ >= std::max(group_size, 1u)) {
    // Ended after the draw (AfterDraw).
    group_members_ = UINT32_MAX;
  }
  return predicate;
}

void TwinDraws::AfterDraw(CommandRecorder& command_buffer) {
  if (group_open_ && group_members_ == UINT32_MAX) {
    CloseGroup(command_buffer);
  }
}

void TwinDraws::CloseGroup(CommandRecorder& command_buffer) {
  if (!group_open_) {
    return;
  }
  Slot& slot = slots_[slot_];
  const uint32_t group = slot.groups - 1;
  command_buffer.CmdVkEndQuery(query_pool_, slot_ * kGroupsPerSlot + group);
  slot.end_render_pass[group] = submitter_->render_pass_serial();
  slot.ended = slot.groups;
  group_open_ = false;
  group_members_ = 0;
}

void TwinDraws::ReadCompletedSlot(Slot& slot, uint32_t slot_index) {
  if (!slot.groups || !slot.submission || submitter_->completed() < slot.submission) {
    return;
  }
  const auto* device = submitter_->vulkan_device();
  std::vector<uint32_t> results(slot.ended);
  if (results.empty() ||
      device->functions().vkGetQueryPoolResults(
          device->device(), query_pool_, slot_index * kGroupsPerSlot, slot.ended,
          results.size() * sizeof(uint32_t), results.data(), sizeof(uint32_t), 0) != VK_SUCCESS) {
    return;
  }
  uint64_t skipped = 0, zero = 0;
  for (uint32_t i = 0; i < slot.ended; ++i) {
    if (!results[i]) {
      ++zero;
      skipped += slot.predicated[i];
    }
  }
  stats_.checked_groups += slot.ended;
  stats_.zero_groups += zero;
  stats_.skipped += skipped;
  window_groups_ += slot.ended;
  window_skipped_ += skipped;
  if (++window_frames_ >= kWindowFrames) {
    if (window_groups_ && window_skipped_ < kPayoff * window_groups_) {
      paused_frames_left_ = kPauseFrames;
    }
    window_frames_ = 0;
    window_groups_ = 0;
    window_skipped_ = 0;
  }
}

void TwinDraws::EndFrame(uint64_t frame_end_submission) {
  if (!submitter_) {
    return;
  }
  slots_[slot_].submission = frame_end_submission;
  slot_ = (slot_ + 1) % kSlots;
  Slot& slot = slots_[slot_];
  ReadCompletedSlot(slot, slot_);
  slot.groups = 0;
  slot.ended = 0;
  slot.copied = 0;
  slot.reset = false;
  slot.submission = 0;
  group_open_ = false;
  group_members_ = 0;
  if (paused_frames_left_) {
    --paused_frames_left_;
    ++stats_.paused_frames;
  }
  records_.clear();
  matched_previous_.swap(matched_now_);
  matched_now_.clear();
  if (learning_) {
    ++stats_.learning_frames;
    learned_.swap(learning_matched_);
    learning_matched_.clear();
    learning_sources_.clear();
  }
  if (frames_to_learning_) {
    --frames_to_learning_;
    learning_ = false;
  } else {
    frames_to_learning_ = kLearnFrames - 1;
    learning_ = true;
  }
  std::lock_guard<std::mutex> lock(memory_mutex_);
  invalidated_.clear();
  invalidated_overflow_ = false;
}

}  // namespace rex::graphics::native
