/**
 * @file        graphics/native/resolve_readback.h
 * @brief       Native renderer: resolves copied back to the CPU (readback_resolve)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              After VulkanCommandProcessor's resolve readback (Xenia, Copyright 2022 Ben
 *              Vanik, BSD license).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/native/readback_completion.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::native {

class NativeSharedMemory;
class Submitter;

// Ranges of the shared memory (where resolves write the guest's bytes,
// ResolveMemory) copied into a host-visible buffer, the GPU waited for. The
// SDK's CommandProcessor decides what is copied back and writes it into guest
// memory (ShouldReadbackResolve, CopyResolveToGuest). Command processor
// thread only.
class ResolveReadback {
 public:
  ResolveReadback() = default;
  ResolveReadback(const ResolveReadback&) = delete;
  ResolveReadback& operator=(const ResolveReadback&) = delete;
  ~ResolveReadback();

  void Initialize(Submitter& submitter, NativeSharedMemory& shared_memory);
  void Shutdown();

  // Copies each (physical address, length) range to the host now, waiting
  // for the GPU. data_out gets each one's bytes (nullptr where that failed),
  // valid until the next call.
  void ReadNow(const std::pair<uint32_t, uint32_t>* ranges, size_t count,
               std::vector<const uint8_t*>& data_out);

  // readback_resolve_full_deferred: records the copy of one resolve
  // destination (physical address, length) into a buffer of its own, not
  // waited for; CompleteDeferred gives its bytes when the guest reads it.
  // False if it couldn't be recorded (ReadNow then).
  bool RecordDeferred(uint32_t address, uint32_t length);
  // Waits for the last RecordDeferred copy of each range (the same address
  // and length) and gives its bytes, nullptr where there is none; valid until
  // the next RecordDeferred of that range.
  void CompleteDeferred(const std::pair<uint32_t, uint32_t>* ranges, size_t count,
                        std::vector<const uint8_t*>& data_out, bool profile_wait = false);
  using AsyncCompletion = std::function<void(const std::vector<const uint8_t*>&)>;
  bool QueueDeferredCompletion(const std::pair<uint32_t, uint32_t>* ranges, size_t count,
                               AsyncCompletion completion);
  bool async_pending() const { return async_pending_.load(std::memory_order_acquire) != 0; }
  // Flush pending CPU readers before a later resolve can change their guest
  // version or reuse their staging storage. Unrelated draws and resolves can
  // continue to record in the meantime.
  void WaitForAsyncReadbacks(uint32_t address = 0, uint32_t length = UINT32_MAX);
  // Before any other GPU writer, finish older overlapping CPU readbacks and
  // discard snapshots of bytes that the writer may replace.
  void InvalidateDeferredCopies(uint32_t address, uint32_t length);
  struct Counters {
    uint64_t copies = 0;
    uint64_t early_submissions = 0;
    uint64_t completion_requests = 0;
    uint64_t waits = 0;
    uint64_t wait_ticks = 0;
    uint64_t invalidated_ranges = 0;
    uint64_t cached_ranges = 0;
    uint64_t allocations = 0;
    uint64_t copy_bytes = 0;
    uint64_t async_batches = 0;
    uint64_t async_wait_ticks = 0;
    uint64_t async_overlap_waits = 0;
    uint64_t deferred_allocated_bytes = 0;
    uint64_t deferred_buffer_count = 0;
    uint64_t deferred_budget_fallbacks = 0;
  };
  Counters TakeCounters();
  // Frees the copies of destinations not resolved for a while.
  void EndFrame(uint64_t frame);

 private:
  bool EnsureBuffer(VkDeviceSize size);
  void DestroyBuffer();

  struct DeferredCopy {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapping = nullptr;
    VkDeviceSize allocation_size = 0;
    // The submission holding the last copy into it.
    uint64_t submission = 0;
    uint64_t last_frame = 0;
    // A later GPU writer can obsolete the bytes without freeing the buffer.
    bool valid = false;
    // Reset by every recorded copy, including another in the same submission.
    bool host_visible = false;
  };
  bool MakeDeferredRoom(VkDeviceSize size);
  bool IsDeferredPinnedLocked(uint64_t key) const;
  bool CreateDeferredBuffer(DeferredCopy& copy, VkDeviceSize size);
  // After the GPU is done with it (Submitter::DestroyAfter), or now.
  void DestroyDeferredBuffer(DeferredCopy& copy, bool now);
  void AsyncCompletionThread();
  struct AsyncJob {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    std::vector<VkMappedMemoryRange> invalidations;
    std::vector<const uint8_t*> data;
    uint64_t submission = 0;
    uint64_t timeout_ns = 0;
    AsyncCompletion complete;
  };
  std::thread async_thread_;
  std::mutex async_mutex_;
  std::condition_variable async_cv_;
  std::deque<AsyncJob> async_jobs_;
  std::vector<std::pair<uint32_t, uint32_t>> async_active_ranges_;
  std::atomic<uint32_t> async_pending_{0};
  std::atomic<uint64_t> async_wait_ticks_{0};
  bool async_shutdown_ = false;

  Submitter* submitter_ = nullptr;
  NativeSharedMemory* shared_memory_ = nullptr;
  // The synchronous buffer may still be busy if submitting or awaiting failed.
  uint64_t buffer_written_submission_ = 0;
  VkBuffer buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
  VkDeviceSize size_ = 0;
  void* mapping_ = nullptr;
  std::vector<VkBufferCopy> regions_;
  std::vector<VkDeviceSize> offsets_;
  // RecordDeferred's copies by destination (DeferredReadbackKey).
  std::unordered_map<uint64_t, DeferredCopy> deferred_;
  // Retirement callbacks may outlive this cache during submitter shutdown.
  std::shared_ptr<DeferredReadbackBudget> deferred_budget_ =
      std::make_shared<DeferredReadbackBudget>();
  std::vector<DeferredCopy*> completion_copies_;
  std::vector<DeferredCopy*> invalidation_copies_;
  std::vector<VkMappedMemoryRange> invalidation_ranges_;
  bool submit_deferred_early_ = false;
  Counters counters_;
  uint64_t frame_ = 0;
};

}  // namespace rex::graphics::native
