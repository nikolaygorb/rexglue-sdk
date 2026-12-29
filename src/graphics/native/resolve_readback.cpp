/**
 * @file        graphics/native/resolve_readback.cpp
 * @brief       Native renderer: resolves copied back to the CPU (readback_resolve)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              After VulkanCommandProcessor's resolve readback (Xenia, Copyright 2022 Ben
 *              Vanik, BSD license).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/native/resolve_readback.h>

#include <algorithm>
#include <utility>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/graphics/native/shared_memory.h>
#include <rex/graphics/native/submission.h>
#include <rex/graphics/shared_memory.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_BOOL(native_submit_deferred_readbacks, false, "GPU",
                    "Experimental Native readback: submit a recorded deferred resolve copy "
                    "immediately so the GPU can start it before the CPU asks for its bytes. "
                    "Adds submissions; off keeps the normal submission boundaries")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DECLARE(int32_t, readback_resolve_cpu_wait_limit_ms);

namespace rex::graphics::native {

namespace util = ui::vulkan::util;

namespace {
// Each range from an offset aligned for any texel size and for
// nonCoherentAtomSize in practice.
constexpr VkDeviceSize kRangeAlignment = 256;
// A deferred copy's buffer grows in these steps.
constexpr VkDeviceSize kDeferredAlignment = VkDeviceSize(64) << 10;
// Frames a destination's deferred copy is kept without a resolve to it.
constexpr uint64_t kDeferredKeepFrames = 120;
}  // namespace

ResolveReadback::~ResolveReadback() {
  Shutdown();
}

void ResolveReadback::Initialize(Submitter& submitter, NativeSharedMemory& shared_memory) {
  submitter_ = &submitter;
  shared_memory_ = &shared_memory;
  submit_deferred_early_ = REXCVAR_GET(native_submit_deferred_readbacks);
  if (submit_deferred_early_) {
    REXGPU_INFO("Native renderer: deferred readback copies submitted early");
  }
  if (submitter.async_waits_available()) {
    async_shutdown_ = false;
    try {
      async_thread_ = std::thread([this] { AsyncCompletionThread(); });
    } catch (const std::system_error&) {
      REXGPU_WARN("Native renderer: could not start the deferred readback completion thread");
    }
  }
}

void ResolveReadback::Shutdown() {
  if (async_thread_.joinable()) {
    {
      std::lock_guard lock(async_mutex_);
      async_shutdown_ = true;
    }
    async_cv_.notify_all();
    async_thread_.join();
  }
  if (submitter_) {
    DestroyBuffer();
    // The caller has waited for the GPU.
    for (auto& [key, copy] : deferred_) {
      DestroyDeferredBuffer(copy, true);
    }
  }
  deferred_.clear();
  completion_copies_.clear();
  invalidation_copies_.clear();
  invalidation_ranges_.clear();
  counters_ = {};
  async_wait_ticks_.store(0, std::memory_order_relaxed);
  submitter_ = nullptr;
  shared_memory_ = nullptr;
}

void ResolveReadback::DestroyBuffer() {
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (mapping_) {
    dfn.vkUnmapMemory(device, memory_);
    mapping_ = nullptr;
  }
  util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, buffer_);
  util::DestroyAndNullHandle(dfn.vkFreeMemory, device, memory_);
  size_ = 0;
  buffer_written_submission_ = 0;
}

bool ResolveReadback::EnsureBuffer(VkDeviceSize size) {
  if (buffer_ != VK_NULL_HANDLE && size_ >= size) {
    return true;
  }
  // The caller has settled the last copy. Allocate first so a failure leaves
  // the existing smaller buffer usable.
  VkDeviceSize new_size = rex::align(size, VkDeviceSize(1) << 20);
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkBuffer new_buffer = VK_NULL_HANDLE;
  VkDeviceMemory new_memory = VK_NULL_HANDLE;
  void* new_mapping = nullptr;
  if (!util::CreateDedicatedAllocationBuffer(vulkan_device, new_size,
                                             VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                             util::MemoryPurpose::kReadback, new_buffer, new_memory)) {
    REXGPU_ERROR("Native renderer: failed to create a {} MB resolve readback buffer",
                 new_size >> 20);
    return false;
  }
  const auto& dfn = vulkan_device->functions();
  const auto device = vulkan_device->device();
  if (dfn.vkMapMemory(device, new_memory, 0, VK_WHOLE_SIZE, 0, &new_mapping) != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to map the resolve readback buffer");
    dfn.vkDestroyBuffer(device, new_buffer, nullptr);
    dfn.vkFreeMemory(device, new_memory, nullptr);
    return false;
  }
  DestroyBuffer();
  buffer_ = new_buffer;
  memory_ = new_memory;
  mapping_ = new_mapping;
  size_ = new_size;
  return true;
}

void ResolveReadback::ReadNow(const std::pair<uint32_t, uint32_t>* ranges, size_t count,
                              std::vector<const uint8_t*>& data_out) {
  data_out.assign(count, nullptr);
  if (!submitter_ || !count) {
    return;
  }
  // Where each range goes in the buffer; UINT64_MAX for one outside the
  // shared memory.
  offsets_.assign(count, UINT64_MAX);
  VkDeviceSize total = 0;
  for (size_t i = 0; i < count; ++i) {
    auto [address, length] = ranges[i];
    address &= 0x1FFFFFFF;
    if (!length || length > SharedMemory::kBufferSize - address) {
      continue;
    }
    offsets_[i] = total;
    total += rex::align(VkDeviceSize(length), kRangeAlignment);
  }
  if (!total || !AwaitReadbackWrite(buffer_written_submission_,
                                   [this] { return submitter_->completed(); },
                                   [this](uint64_t id) { return submitter_->AwaitRecorded(id); }) ||
      !EnsureBuffer(total)) {
    return;
  }

  // After the resolves' compute writes into the shared memory.
  shared_memory_->Use(NativeSharedMemory::Usage::kRead);
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kReadback);
  if (command_buffer == nullptr) {
    return;
  }
  regions_.clear();
  for (size_t i = 0; i < count; ++i) {
    if (offsets_[i] == UINT64_MAX) {
      continue;
    }
    VkBufferCopy& region = regions_.emplace_back();
    region.srcOffset = VkDeviceSize(ranges[i].first & 0x1FFFFFFF);
    region.dstOffset = offsets_[i];
    region.size = VkDeviceSize(ranges[i].second);
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  command_buffer->CmdVkCopyBuffer(shared_memory_->buffer(), buffer_, uint32_t(regions_.size()),
                                  regions_.data());
  VkMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                       0, 1, &barrier, 0, nullptr, 0, nullptr);
  // Submitted and waited for here.
  buffer_written_submission_ = submitter_->current();
  if (!submitter_->AwaitRecorded(buffer_written_submission_)) {
    return;
  }
  buffer_written_submission_ = 0;
  VkMappedMemoryRange memory_range = {};
  memory_range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
  memory_range.memory = memory_;
  memory_range.offset = 0;
  memory_range.size = VK_WHOLE_SIZE;
  if (dfn.vkInvalidateMappedMemoryRanges(device, 1, &memory_range) != VK_SUCCESS) {
    return;
  }
  const uint8_t* mapping = static_cast<const uint8_t*>(mapping_);
  for (size_t i = 0; i < count; ++i) {
    if (offsets_[i] != UINT64_MAX) {
      data_out[i] = mapping + offsets_[i];
    }
  }
}

bool ResolveReadback::CreateDeferredBuffer(DeferredCopy& copy, VkDeviceSize size) {
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkDeviceSize allocation_size = 0;
  if (!util::CreateDedicatedAllocationBuffer(vulkan_device, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                             util::MemoryPurpose::kReadback, copy.buffer,
                                             copy.memory, nullptr, &allocation_size)) {
    REXGPU_ERROR("Native renderer: failed to create a deferred resolve readback buffer");
    copy.buffer = VK_NULL_HANDLE;
    copy.memory = VK_NULL_HANDLE;
    return false;
  }
  // The driver can round the allocation up beyond the requested buffer size.
  if (!deferred_budget_->CanAllocate(allocation_size)) {
    DestroyDeferredBuffer(copy, true);
    ++counters_.deferred_budget_fallbacks;
    return false;
  }
  copy.allocation_size = allocation_size;
  deferred_budget_->Allocated(allocation_size);
  if (vulkan_device->functions().vkMapMemory(vulkan_device->device(), copy.memory, 0,
                                             VK_WHOLE_SIZE, 0, &copy.mapping) != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to map a deferred resolve readback buffer");
    copy.mapping = nullptr;
    DestroyDeferredBuffer(copy, true);
    return false;
  }
  ++counters_.allocations;
  return true;
}

void ResolveReadback::DestroyDeferredBuffer(DeferredCopy& copy, bool now) {
  VkBuffer buffer = copy.buffer;
  VkDeviceMemory memory = copy.memory;
  bool mapped = copy.mapping != nullptr;
  VkDeviceSize allocation_size = copy.allocation_size;
  copy = DeferredCopy();
  if (buffer == VK_NULL_HANDLE && memory == VK_NULL_HANDLE) {
    return;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  auto destroy = [vulkan_device, buffer, memory, mapped, allocation_size,
                  budget = deferred_budget_]() {
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    if (mapped) {
      dfn.vkUnmapMemory(device, memory);
    }
    if (buffer != VK_NULL_HANDLE) {
      dfn.vkDestroyBuffer(device, buffer, nullptr);
    }
    if (memory != VK_NULL_HANDLE) {
      dfn.vkFreeMemory(device, memory, nullptr);
    }
    if (allocation_size) {
      budget->Released(allocation_size);
    }
  };
  if (now) {
    destroy();
  } else {
    submitter_->DestroyAfter(std::move(destroy));
  }
}

bool ResolveReadback::IsDeferredPinnedLocked(uint64_t key) const {
  if (DeferredReadbackPinned(key, async_active_ranges_)) {
    return true;
  }
  for (const AsyncJob& job : async_jobs_) {
    if (DeferredReadbackPinned(key, job.ranges)) {
      return true;
    }
  }
  return false;
}

bool ResolveReadback::MakeDeferredRoom(VkDeviceSize size) {
  if (deferred_budget_->CanAllocate(size)) {
    return true;
  }
  if (size > DeferredReadbackBudget::kMaxBytes) {
    return false;
  }
  submitter_->DestroyCompleted();
  const uint64_t completed = submitter_->completed();
  std::lock_guard lock(async_mutex_);
  // Only free unpinned copies whose GPU writes have already completed.
  // Otherwise the budget includes their allocation until its retirement.
  while (!deferred_budget_->CanAllocate(size)) {
    auto oldest = deferred_.end();
    for (auto it = deferred_.begin(); it != deferred_.end(); ++it) {
      if (it->second.submission <= completed && !IsDeferredPinnedLocked(it->first) &&
          (oldest == deferred_.end() || it->second.last_frame < oldest->second.last_frame)) {
        oldest = it;
      }
    }
    if (oldest == deferred_.end()) {
      return false;
    }
    DestroyDeferredBuffer(oldest->second, true);
    deferred_.erase(oldest);
  }
  return true;
}

bool ResolveReadback::RecordDeferred(uint32_t address, uint32_t length) {
  address &= 0x1FFFFFFF;
  if (!submitter_ || !length || length > SharedMemory::kBufferSize - address) {
    return false;
  }
  WaitForAsyncReadbacks(address, length);
  const uint64_t key = DeferredReadbackKey(address, length);
  auto it = deferred_.find(key);
  if (it == deferred_.end()) {
    const VkDeviceSize size = rex::align(VkDeviceSize(length), kDeferredAlignment);
    if (!MakeDeferredRoom(size)) {
      ++counters_.deferred_budget_fallbacks;
      return false;
    }
    it = deferred_.try_emplace(key).first;
    if (!CreateDeferredBuffer(it->second, size)) {
      deferred_.erase(it);
      return false;
    }
  }
  DeferredCopy& copy = it->second;
  copy.valid = false;
  copy.host_visible = false;
  // After the resolves' compute writes into the shared memory.
  shared_memory_->Use(NativeSharedMemory::Usage::kRead);
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kReadback);
  if (command_buffer == nullptr) {
    return false;
  }
  if (copy.submission) {
    // The staging allocation can be reused before an earlier copy has
    // reached the GPU. Its host-read barrier did not order a subsequent
    // transfer write. Order the two writes to this allocation explicitly.
    VkBufferMemoryBarrier reuse_barrier = {};
    reuse_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    reuse_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    reuse_barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    reuse_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    reuse_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    reuse_barrier.buffer = copy.buffer;
    reuse_barrier.size = VkDeviceSize(length);
    command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1,
                                         &reuse_barrier, 0, nullptr);
  }
  VkBufferCopy region = {};
  region.srcOffset = VkDeviceSize(address);
  region.dstOffset = 0;
  region.size = VkDeviceSize(length);
  command_buffer->CmdVkCopyBuffer(shared_memory_->buffer(), copy.buffer, 1, &region);
  VkMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                       0, 1, &barrier, 0, nullptr, 0, nullptr);
  copy.submission = submitter_->current();
  copy.last_frame = frame_;
  copy.valid = true;
  ++counters_.copies;
  counters_.copy_bytes += length;
  if (submit_deferred_early_) {
    if (!submitter_->Submit()) {
      copy.valid = false;
      return false;
    }
    ++counters_.early_submissions;
  }
  return true;
}

void ResolveReadback::CompleteDeferred(const std::pair<uint32_t, uint32_t>* ranges, size_t count,
                                       std::vector<const uint8_t*>& data_out, bool profile_wait) {
  data_out.assign(count, nullptr);
  if (!submitter_ || !count) {
    return;
  }
  ++counters_.completion_requests;
  completion_copies_.clear();
  completion_copies_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    auto it = deferred_.find(DeferredReadbackKey(ranges[i].first, ranges[i].second));
    DeferredCopy* copy = it != deferred_.end() && it->second.valid && it->second.mapping &&
                                 it->second.submission
                             ? &it->second
                             : nullptr;
    completion_copies_.push_back(copy);
    if (copy && copy->host_visible) {
      ++counters_.cached_ranges;
    }
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const bool completed = CompleteDeferredCopies(
      completion_copies_, invalidation_copies_,
      [&](uint64_t submission) {
        ++counters_.waits;
        const uint64_t start = profile_wait ? rex::chrono::Clock::QueryHostTickCount() : 0;
        const bool ok = submitter_->Await(submission);
        if (profile_wait) {
          counters_.wait_ticks += rex::chrono::Clock::QueryHostTickCount() - start;
        }
        return ok;
      },
      [&](const std::vector<DeferredCopy*>& copies) {
        invalidation_ranges_.clear();
        for (const DeferredCopy* copy : copies) {
          VkMappedMemoryRange range = {};
          range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
          range.memory = copy->memory;
          range.offset = 0;
          range.size = VK_WHOLE_SIZE;
          invalidation_ranges_.push_back(range);
        }
        const VkResult result = dfn.vkInvalidateMappedMemoryRanges(
            device, uint32_t(invalidation_ranges_.size()), invalidation_ranges_.data());
        if (result != VK_SUCCESS) {
          REXGPU_ERROR("Native renderer: deferred readback invalidation failed ({})", int32_t(result));
          return false;
        }
        counters_.invalidated_ranges += invalidation_ranges_.size();
        return true;
      });
  if (completed) {
    for (size_t i = 0; i < count; ++i) {
      if (completion_copies_[i]) {
        data_out[i] = static_cast<const uint8_t*>(completion_copies_[i]->mapping);
      }
    }
  }
}

ResolveReadback::Counters ResolveReadback::TakeCounters() {
  counters_.async_wait_ticks = async_wait_ticks_.exchange(0, std::memory_order_relaxed);
  counters_.deferred_allocated_bytes = deferred_budget_->bytes;
  counters_.deferred_buffer_count = deferred_budget_->buffers;
  return std::exchange(counters_, {});
}

bool ResolveReadback::QueueDeferredCompletion(
    const std::pair<uint32_t, uint32_t>* ranges, size_t count, AsyncCompletion completion) {
  if (!async_thread_.joinable() || !count) {
    return false;
  }
  AsyncJob job;
  for (size_t i = 0; i < count; ++i) {
    const auto [address, length] = ranges[i];
    auto it = deferred_.find(DeferredReadbackKey(address, length));
    if (it == deferred_.end() || !it->second.valid || !it->second.mapping || !it->second.submission) {
      return false;
    }
    const DeferredCopy& copy = it->second;
    job.submission = std::max(job.submission, copy.submission);
    VkMappedMemoryRange range = {};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = copy.memory;
    range.size = VK_WHOLE_SIZE;
    job.invalidations.push_back(range);
    job.data.push_back(static_cast<const uint8_t*>(copy.mapping));
    job.ranges.push_back(ranges[i]);
  }
  // A completed copy is cheaper to finish directly on the command processor.
  if (job.submission <= submitter_->completed() ||
      !submitter_->PrepareAsyncWait(job.submission)) {
    return false;
  }
  job.timeout_ns = uint64_t(std::max(REXCVAR_GET(readback_resolve_cpu_wait_limit_ms), 1)) * 1000000;
  job.complete = std::move(completion);
  {
    std::lock_guard lock(async_mutex_);
    async_jobs_.push_back(std::move(job));
    async_pending_.fetch_add(1, std::memory_order_release);
  }
  ++counters_.async_batches;
  async_cv_.notify_one();
  return true;
}

void ResolveReadback::AsyncCompletionThread() {
  for (;;) {
    AsyncJob job;
    {
      std::unique_lock lock(async_mutex_);
      async_cv_.wait(lock, [&] { return async_shutdown_ || !async_jobs_.empty(); });
      if (async_jobs_.empty()) {
        return;
      }
      job = std::move(async_jobs_.front());
      async_jobs_.pop_front();
      async_active_ranges_ = job.ranges;
    }
    const uint64_t start = rex::chrono::Clock::QueryHostTickCount();
    bool ready = submitter_->WaitAsync(job.submission, job.timeout_ns);
    async_wait_ticks_.fetch_add(rex::chrono::Clock::QueryHostTickCount() - start,
                               std::memory_order_relaxed);
    if (ready) {
      const auto* device = submitter_->vulkan_device();
      ready = device->functions().vkInvalidateMappedMemoryRanges(
          device->device(), uint32_t(job.invalidations.size()), job.invalidations.data()) ==
          VK_SUCCESS;
    }
    if (!ready) {
      REXGPU_WARN("Native renderer: asynchronous resolve readback failed (submission {})",
                  job.submission);
      std::fill(job.data.begin(), job.data.end(), nullptr);
    }
    // The guest memory callback is complete before allowing the CP to reuse
    // the staging buffers or advance the overlapping destination.
    job.complete(job.data);
    {
      std::lock_guard lock(async_mutex_);
      async_active_ranges_.clear();
      async_pending_.fetch_sub(1, std::memory_order_release);
    }
    async_cv_.notify_all();
  }
}

void ResolveReadback::WaitForAsyncReadbacks(uint32_t address, uint32_t length) {
  if (!async_pending() || !length) {
    return;
  }
  const uint32_t page_size = uint32_t(rex::memory::page_size());
  const auto overlaps = [&](const auto& range) {
    return ReadbackRangesOverlap(address, length, range.first, range.second, page_size);
  };
  auto has_overlap = [&] {
    if (std::any_of(async_active_ranges_.begin(), async_active_ranges_.end(), overlaps)) {
      return true;
    }
    for (const auto& job : async_jobs_) {
      if (std::any_of(job.ranges.begin(), job.ranges.end(), overlaps)) {
        return true;
      }
    }
    return false;
  };
  std::unique_lock lock(async_mutex_);
  if (!has_overlap()) {
    return;
  }
  ++counters_.async_overlap_waits;
  // Send the draws recorded since the handoff so the queue can run them
  // while the CPU reader completes.
  lock.unlock();
  if (submitter_->is_open()) {
    submitter_->Submit();
  }
  lock.lock();
  async_cv_.wait(lock, [&] { return !has_overlap(); });
}

void ResolveReadback::InvalidateDeferredCopies(uint32_t address, uint32_t length) {
  if (!length || deferred_.empty()) {
    return;
  }
  address &= 0x1FFFFFFF;
  WaitForAsyncReadbacks(address, length);
  // A CPU fetch that has not been handed off yet must fall back to reading
  // the current shared memory rather than replaying an older resolve copy.
  // Keep the staging allocation available for the next resolve to the same
  // destination. Its last submission still orders writes to the buffer.
  for (auto& [key, copy] : deferred_) {
    const uint32_t copy_address = uint32_t(key >> 32);
    const uint32_t copy_length = uint32_t(key);
    if (ReadbackRangesOverlap(address, length, copy_address, copy_length)) {
      copy.valid = false;
      copy.host_visible = false;
    }
  }
}

void ResolveReadback::EndFrame(uint64_t frame) {
  frame_ = frame;
  if (deferred_.empty() || frame < kDeferredKeepFrames) {
    return;
  }
  const uint64_t completed = submitter_->completed();
  std::lock_guard lock(async_mutex_);
  for (auto it = deferred_.begin(); it != deferred_.end();) {
    if (it->second.last_frame + kDeferredKeepFrames < frame &&
        !IsDeferredPinnedLocked(it->first)) {
      DestroyDeferredBuffer(it->second, it->second.submission <= completed);
      it = deferred_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace rex::graphics::native
