#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/vulkan/deferred_command_buffer.h>
#include <rex/graphics/vulkan/gpu_time.h>
#include <rex/graphics/vulkan/graphics_system.h>
#include <rex/graphics/vulkan/pipeline_cache.h>
#include <rex/graphics/vulkan/primitive_processor.h>
#include <rex/graphics/vulkan/query_pool.h>
#include <rex/graphics/vulkan/render_target_cache.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/graphics/vulkan/shared_memory.h>
#include <rex/graphics/vulkan/texture_cache.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/vulkan/gpu_completion_timeline.h>
#include <rex/ui/vulkan/linked_type_descriptor_set_allocator.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/provider.h>
#include <rex/ui/vulkan/upload_buffer_pool.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor : public CommandProcessor {
 public:
  // Single-descriptor layouts for use within a single frame.
  enum class SingleTransientDescriptorLayout {
    kStorageBufferCompute,
    kStorageBufferPairCompute,
    kCount,
  };

  class ScratchBufferAcquisition {
   public:
    explicit ScratchBufferAcquisition() = default;
    explicit ScratchBufferAcquisition(VulkanCommandProcessor& command_processor, VkBuffer buffer,
                                      VkPipelineStageFlags stage_mask, VkAccessFlags access_mask)
        : command_processor_(&command_processor),
          buffer_(buffer),
          stage_mask_(stage_mask),
          access_mask_(access_mask) {}

    ScratchBufferAcquisition(const ScratchBufferAcquisition& acquisition) = delete;
    ScratchBufferAcquisition& operator=(const ScratchBufferAcquisition& acquisition) = delete;

    ScratchBufferAcquisition(ScratchBufferAcquisition&& acquisition) {
      command_processor_ = acquisition.command_processor_;
      buffer_ = acquisition.buffer_;
      stage_mask_ = acquisition.stage_mask_;
      access_mask_ = acquisition.access_mask_;
      acquisition.command_processor_ = nullptr;
      acquisition.buffer_ = VK_NULL_HANDLE;
      acquisition.stage_mask_ = 0;
      acquisition.access_mask_ = 0;
    }
    ScratchBufferAcquisition& operator=(ScratchBufferAcquisition&& acquisition) {
      if (this == &acquisition) {
        return *this;
      }
      // Assigning over a held acquisition ends it, as destruction does;
      // otherwise the scratch buffer would stay in use for good.
      Release();
      command_processor_ = acquisition.command_processor_;
      buffer_ = acquisition.buffer_;
      stage_mask_ = acquisition.stage_mask_;
      access_mask_ = acquisition.access_mask_;
      acquisition.command_processor_ = nullptr;
      acquisition.buffer_ = VK_NULL_HANDLE;
      acquisition.stage_mask_ = 0;
      acquisition.access_mask_ = 0;
      return *this;
    }

    ~ScratchBufferAcquisition() { Release(); }

    // VK_NULL_HANDLE if failed to acquire or if moved.
    VkBuffer buffer() const { return buffer_; }

    VkPipelineStageFlags GetStageMask() const { return stage_mask_; }
    VkPipelineStageFlags SetStageMask(VkPipelineStageFlags new_stage_mask) {
      VkPipelineStageFlags old_stage_mask = stage_mask_;
      stage_mask_ = new_stage_mask;
      return old_stage_mask;
    }
    VkAccessFlags GetAccessMask() const { return access_mask_; }
    VkAccessFlags SetAccessMask(VkAccessFlags new_access_mask) {
      VkAccessFlags old_access_mask = access_mask_;
      access_mask_ = new_access_mask;
      return old_access_mask;
    }

   private:
    void Release() {
      if (buffer_ != VK_NULL_HANDLE) {
        assert_true(command_processor_->scratch_buffer_used_);
        assert_true(command_processor_->scratch_buffer_ == buffer_);
        command_processor_->scratch_buffer_last_stage_mask_ = stage_mask_;
        command_processor_->scratch_buffer_last_access_mask_ = access_mask_;
        command_processor_->scratch_buffer_last_usage_submission_ =
            command_processor_->GetCurrentSubmission();
        command_processor_->scratch_buffer_used_ = false;
        buffer_ = VK_NULL_HANDLE;
      }
    }

    VulkanCommandProcessor* command_processor_ = nullptr;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkPipelineStageFlags stage_mask_ = 0;
    VkAccessFlags access_mask_ = 0;
  };

  VulkanCommandProcessor(VulkanGraphicsSystem* graphics_system, system::KernelState* kernel_state);
  ~VulkanCommandProcessor();

  void ClearCaches() override;
  // The graphics card's time by kind (vulkan_gpu_time): the work recorded from
  // now on is of this kind. Returns the kind it replaced. A timestamp is written
  // only where the kind changes after commands were recorded.
  GpuSection SetGpuSection(GpuSection section);
  // A section for the lifetime of the object, then back to the one before.
  class ScopedGpuSection {
   public:
    ScopedGpuSection(VulkanCommandProcessor& command_processor, GpuSection section)
        : command_processor_(command_processor),
          previous_(command_processor.SetGpuSection(section)) {}
    ~ScopedGpuSection() { command_processor_.SetGpuSection(previous_); }
    ScopedGpuSection(const ScopedGpuSection&) = delete;
    ScopedGpuSection& operator=(const ScopedGpuSection&) = delete;

   private:
    VulkanCommandProcessor& command_processor_;
    GpuSection previous_;
  };

  // A device-local allocation failed: free unused render targets at the frame
  // end (vulkan_render_target_trim_percent).
  void RequestRenderTargetTrim() { render_target_trim_requested_ = true; }
  void InvalidateGpuMemory() override;
  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking,
                               std::function<void()> completion_callback = nullptr) override;

  void TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) override;
  void RestoreEdramSnapshot(const void* snapshot, uint32_t size) override;

  void PollCompletedSubmission() override;

  ui::vulkan::VulkanDevice* GetVulkanDevice() const {
    // The provider creates the device before this processor and destroys it
    // after, so the constructor keeps the pointer: the virtual provider() call,
    // several times a draw, was about 1% of the command processor (FH1 0361).
    if (vulkan_device_) [[likely]] {
      return vulkan_device_;
    }
    return static_cast<const ui::vulkan::VulkanProvider*>(graphics_system_->provider())
        ->vulkan_device();
  }

  bool CompileGlslToSpirv(VkShaderStageFlagBits stage, std::string_view source,
                          std::vector<uint32_t>& spirv_out, std::string& error_out) const;

  // Returns the deferred drawing command list for the currently open
  // submission.
  DeferredCommandBuffer& deferred_command_buffer() {
    assert_true(submission_open_);
    return deferred_command_buffer_;
  }
  // Barriers pushed and not submitted yet (render target update reuse checks).
  size_t GetPendingBarrierCount() const {
    return pending_barriers_buffer_memory_barriers_.size() +
           pending_barriers_image_memory_barriers_.size() + pending_barriers_.size();
  }

  bool submission_open() const { return submission_open_; }
  uint64_t GetCurrentSubmission() const { return completion_timeline_.GetUpcomingSubmission(); }
  uint64_t GetCompletedSubmission() const override {
    return completion_timeline_.GetCompletedSubmissionFromLastUpdate();
  }

  // Sparse binds are:
  // - In a single submission, all submitted in one vkQueueBindSparse.
  // - Sent to the queue without waiting for a semaphore.
  // Thus, multiple sparse binds between the completed and the current
  // submission, and within one submission, must not touch any overlapping
  // memory regions.
  void SparseBindBuffer(VkBuffer buffer, uint32_t bind_count, const VkSparseMemoryBind* binds,
                        VkPipelineStageFlags wait_stage_mask);

  uint64_t GetCurrentFrame() const { return frame_current_; }
  uint64_t GetCompletedFrame() const { return frame_completed_; }

  // Submission must be open to insert barriers. If no pipeline stages access
  // the resource in a synchronization scope, the stage masks should be 0 (top /
  // bottom of pipe should be specified only if explicitly needed). Returning
  // true if the barrier has actually been inserted and not dropped.
  bool PushBufferMemoryBarrier(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                               VkPipelineStageFlags src_stage_mask,
                               VkPipelineStageFlags dst_stage_mask, VkAccessFlags src_access_mask,
                               VkAccessFlags dst_access_mask,
                               uint32_t src_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                               uint32_t dst_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                               bool skip_if_equal = true);
  // sample_locations has to stay valid until barriers are submitted.
  bool PushImageMemoryBarrier(VkImage image, const VkImageSubresourceRange& subresource_range,
                              VkPipelineStageFlags src_stage_mask,
                              VkPipelineStageFlags dst_stage_mask, VkAccessFlags src_access_mask,
                              VkAccessFlags dst_access_mask, VkImageLayout old_layout,
                              VkImageLayout new_layout,
                              uint32_t src_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                              uint32_t dst_queue_family_index = VK_QUEUE_FAMILY_IGNORED,
                              bool skip_if_equal = true,
                              const VkSampleLocationsInfoEXT* sample_locations = nullptr);
  // Returns whether any barriers have been submitted - if true is returned, the
  // render pass will also be closed.
  bool SubmitBarriers(bool force_end_render_pass);

  // If not started yet, begins a render pass from the render target cache.
  // Submission must be open.
  void SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      VkRenderPass render_pass, const VulkanRenderTargetCache::Framebuffer* framebuffer);
  // Overload for transfer operations with dynamic rendering.
  void SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      VkRenderPass render_pass, const VulkanRenderTargetCache::Framebuffer* framebuffer,
      VkImageView transfer_dest_view, bool transfer_dest_is_depth);
  // Must be called before doing anything outside the render pass scope,
  // including adding pipeline barriers that are not a part of the render pass
  // scope. Submission must be open.
  void EndRenderPass();

  // Shared memory upload hoisting (VulkanSharedMemory::UploadRanges): in a
  // render pass begun for guest draws, an upload of pages that no draw in the
  // render pass has read yet is recorded before the render pass (after the
  // barriers preceding it) instead of ending it. Without this, every vertex or
  // index upload in a render pass ends it, copies between two barriers and
  // begins it again.
  // Whether an upload of these shared memory pages (first, count) can be
  // hoisted now.
  bool CanHoistSharedMemoryUpload(
      const std::vector<std::pair<uint32_t, uint32_t>>& upload_page_ranges) const;
  // A new value for every render pass that hoisted commands can go before.
  uint64_t hoist_render_pass_serial() const { return hoist_render_pass_serial_; }
  // Between these, the deferred command buffer's commands go before the
  // current render pass.
  void BeginHoistedCommands() { deferred_command_buffer_.SetWritingHoisted(true); }
  void EndHoistedCommands() {
    deferred_command_buffer_.SetWritingHoisted(false);
    deferred_command_buffer_.ExtendHoistPoint(hoist_point_);
  }
  // Records that the GPU reads (or will read, for the upload itself) these
  // bytes of the shared memory in the current render pass, so they are not
  // uploaded before it any more.
  void MarkSharedMemoryReadInRenderPass(uint32_t start, uint32_t length);

  VkDescriptorSetLayout GetSingleTransientDescriptorLayout(
      SingleTransientDescriptorLayout transient_descriptor_layout) const {
    return descriptor_set_layouts_single_transient_[size_t(transient_descriptor_layout)];
  }
  // A frame must be open.
  VkDescriptorSet AllocateSingleTransientDescriptor(
      SingleTransientDescriptorLayout transient_descriptor_layout);

  // The returned reference is valid until a cache clear.
  VkDescriptorSetLayout GetTextureDescriptorSetLayout(bool is_vertex, size_t texture_count,
                                                      size_t sampler_count);
  // The returned reference is valid until a cache clear.
  const VulkanPipelineCache::PipelineLayoutProvider* GetPipelineLayout(size_t texture_count_pixel,
                                                                       size_t sampler_count_pixel,
                                                                       size_t texture_count_vertex,
                                                                       size_t sampler_count_vertex);

  // Returns a single temporary GPU-side buffer within a submission for tasks
  // like texture untiling and resolving. May push a buffer memory barrier into
  // the initial usage. Submission must be open.
  ScratchBufferAcquisition AcquireScratchGpuBuffer(VkDeviceSize size,
                                                   VkPipelineStageFlags initial_stage_mask,
                                                   VkAccessFlags initial_access_mask);

  // Binds a graphics pipeline for host-specific purposes, invalidating the
  // affected state. keep_dynamic_* must be false (to invalidate the dynamic
  // state after binding the pipeline with the same state being static, or if
  // the caller changes the dynamic state bypassing the VulkanCommandProcessor)
  // unless the caller has these state variables as dynamic and uses the
  // tracking in VulkanCommandProcessor to modify them.
  void BindExternalGraphicsPipeline(VkPipeline pipeline, bool keep_dynamic_depth_bias = false,
                                    bool keep_dynamic_blend_constants = false,
                                    bool keep_dynamic_stencil_mask_ref = false);
  void BindExternalComputePipeline(VkPipeline pipeline);
  void SetViewport(const VkViewport& viewport);
  void SetScissor(const VkRect2D& scissor);

  // Returns the text to display in the GPU backend name in the window title.
  std::string GetWindowTitleText() const override;

 protected:
  bool SetupContext() override;
  void ShutdownContext() override;

  void WriteRegister(uint32_t index, uint32_t value) override;
  void WriteRegistersFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers) override;

  void OnGammaRamp256EntryTableValueWritten() override;
  void OnGammaRampPWLValueWritten() override;
  void OnPrimaryBufferEnd() override;
  void OnGuestMemorySyncPoint() override;
  SharedMemory* GetSharedMemoryForStats() const override { return shared_memory_.get(); }
  // frame_stats_interval: the graphics card time of the submissions (as
  // vulkan_gpu_time), submissions, draw render passes and pipeline binds.
  void CollectRendererFrameCounters(RendererFrameCounters& counters) override;

  void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                 uint32_t frontbuffer_height) override;

  Shader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                     const uint32_t* host_address, uint32_t dword_count) override;

  bool IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                 IndexBufferInfo* index_buffer_info, bool major_mode_explicit) override;
  bool IssueCopy() override;
  // Device-loss breadcrumbs: the work recorded with a resolve (ReIGlue 1100).
  ui::GpuBreadcrumbDetails ResolveBreadcrumbDetails();
  void InitializeTrace() override;

  bool CanReadBackResolvesNow() const override { return true; }
  void ReadBackResolvesNow(const ResolveFetch* fetches, size_t count,
                           std::vector<const uint8_t*>& data_out) override;
  bool CanDeferResolveReadbacks() const override { return true; }
  void CompleteDeferredReadbacks(const ResolveFetch* fetches, size_t count,
                                 std::vector<const uint8_t*>& data_out) override;

 private:
  // GetVulkanDevice's pointer, set in the constructor body (null while the
  // members are constructed).
  ui::vulkan::VulkanDevice* vulkan_device_ = nullptr;

  struct CommandBuffer {
    VkCommandPool pool;
    VkCommandBuffer buffer;
  };

  // Threaded submission (vulkan_threaded_submission): EndSubmission hands the
  // closed submission to a thread that records its deferred commands into the
  // Vulkan command buffer and submits it, while the command processor goes on
  // with the next packets.
  struct SubmissionJob {
    uint64_t submission = 0;
    DeferredCommandBuffer::Streams streams;
    VulkanQueryPool::ResolveBatch resolve_batch;
    CommandBuffer command_buffer = {};
    VkFence fence = VK_NULL_HANDLE;
    std::vector<VkSemaphore> wait_semaphores;
    std::vector<VkPipelineStageFlags> wait_stage_masks;
    // The submission's timestamp queries, written around the replay.
    GpuTimeRange gpu_time;
    // Instead of a submission: work to run on the thread after the jobs before
    // it, the presenter's publish step.
    std::function<void()> callback;
  };

  struct SparseBufferBind {
    VkBuffer buffer;
    size_t bind_offset;
    uint32_t bind_count;
  };

  union TextureDescriptorSetLayoutKey {
    uint32_t key;
    struct {
      // If texture and sampler counts are both 0, use
      // descriptor_set_layout_empty_ instead as these are owning references.
      uint32_t texture_count : 16;
      uint32_t sampler_count : 15;
      uint32_t is_vertex : 1;
    };

    TextureDescriptorSetLayoutKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const TextureDescriptorSetLayoutKey& key) const {
        return std::hash<decltype(key.key)>{}(key.key);
      }
    };
    bool operator==(const TextureDescriptorSetLayoutKey& other_key) const {
      return key == other_key.key;
    }
    bool operator!=(const TextureDescriptorSetLayoutKey& other_key) const {
      return !(*this == other_key);
    }
  };

  union PipelineLayoutKey {
    uint64_t key;
    struct {
      // Pixel textures in the low bits since those are varied much more
      // commonly.
      uint16_t texture_count_pixel;
      uint16_t sampler_count_pixel;
      uint16_t texture_count_vertex;
      uint16_t sampler_count_vertex;
    };

    PipelineLayoutKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const PipelineLayoutKey& key) const {
        return std::hash<decltype(key.key)>{}(key.key);
      }
    };
    bool operator==(const PipelineLayoutKey& other_key) const { return key == other_key.key; }
    bool operator!=(const PipelineLayoutKey& other_key) const { return !(*this == other_key); }
  };

  class PipelineLayout : public VulkanPipelineCache::PipelineLayoutProvider {
   public:
    explicit PipelineLayout(VkPipelineLayout pipeline_layout,
                            VkDescriptorSetLayout descriptor_set_layout_textures_vertex_ref,
                            VkDescriptorSetLayout descriptor_set_layout_textures_pixel_ref)
        : pipeline_layout_(pipeline_layout),
          descriptor_set_layout_textures_vertex_ref_(descriptor_set_layout_textures_vertex_ref),
          descriptor_set_layout_textures_pixel_ref_(descriptor_set_layout_textures_pixel_ref) {}
    VkPipelineLayout GetPipelineLayout() const override { return pipeline_layout_; }
    VkDescriptorSetLayout descriptor_set_layout_textures_vertex_ref() const {
      return descriptor_set_layout_textures_vertex_ref_;
    }
    VkDescriptorSetLayout descriptor_set_layout_textures_pixel_ref() const {
      return descriptor_set_layout_textures_pixel_ref_;
    }

   private:
    VkPipelineLayout pipeline_layout_;
    VkDescriptorSetLayout descriptor_set_layout_textures_vertex_ref_;
    VkDescriptorSetLayout descriptor_set_layout_textures_pixel_ref_;
  };

  struct UsedSingleTransientDescriptor {
    uint64_t frame;
    SingleTransientDescriptorLayout layout;
    VkDescriptorSet set;
  };

  struct UsedTextureTransientDescriptorSet {
    uint64_t frame;
    TextureDescriptorSetLayoutKey layout;
    VkDescriptorSet set;
  };

  enum SwapApplyGammaDescriptorSet : uint32_t {
    kSwapApplyGammaDescriptorSetRamp,
    kSwapApplyGammaDescriptorSetSource,

    kSwapApplyGammaDescriptorSetCount,
  };
  enum SwapApplyGammaComputeDescriptorSet : uint32_t {
    kSwapApplyGammaComputeDescriptorSetRamp,
    kSwapApplyGammaComputeDescriptorSetSource,
    kSwapApplyGammaComputeDescriptorSetDestination,

    kSwapApplyGammaComputeDescriptorSetCount,
  };
  struct SwapApplyGammaConstants {
    uint32_t size[2];
  };
  enum SwapFxaaDescriptorSet : uint32_t {
    kSwapFxaaDescriptorSetSource,
    kSwapFxaaDescriptorSetDestination,

    kSwapFxaaDescriptorSetCount,
  };
  struct SwapFxaaConstants {
    uint32_t size[2];
    float size_inv[2];
  };
  // SMAA swap post effect (src/graphics/shaders/smaa*.xesl), three compute
  // passes after the gamma ramp: edge detection, blending weight calculation,
  // neighborhood blending into the guest output.
  enum SwapSmaaDescriptorSet : uint32_t {
    // The linear clamp sampler (immutable).
    kSwapSmaaDescriptorSetSampler,
    // kSwapSmaaSourceCount sampled images.
    kSwapSmaaDescriptorSetSources,
    kSwapSmaaDescriptorSetDestination,

    kSwapSmaaDescriptorSetCount,
  };
  static constexpr uint32_t kSwapSmaaSourceCount = 3;
  struct SwapSmaaConstants {
    uint32_t size[2];
    float size_inv[2];
  };
  enum SwapSmaaPass : size_t {
    kSwapSmaaPassEdgeDetection,
    kSwapSmaaPassBlendingWeightCalculation,
    kSwapSmaaPassNeighborhoodBlending,

    kSwapSmaaPassCount,
  };
  enum SwapSmaaImage : size_t {
    // Intermediate images of the guest output size, fully rewritten every frame.
    // Gamma-corrected color (the output of the gamma ramp).
    kSwapSmaaImageColor,
    kSwapSmaaImageEdges,
    kSwapSmaaImageWeights,
    kSwapSmaaImageIntermediateCount,
    // Lookup textures, uploaded once, then kept in SHADER_READ_ONLY_OPTIMAL.
    kSwapSmaaImageArea = kSwapSmaaImageIntermediateCount,
    kSwapSmaaImageSearch,

    kSwapSmaaImageCount,
  };

  // Framebuffer for the current presenter's guest output image revision, and
  // its usage tracking.
  struct SwapFramebuffer {
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    uint64_t version = UINT64_MAX;
    uint64_t last_submission = 0;
  };

  // BeginSubmission and EndSubmission may be called at any time. If there's an
  // open non-frame submission, BeginSubmission(true) will promote it to a
  // frame. EndSubmission(true) will close the frame no matter whether the
  // submission has already been closed.
  // Unlike on Direct3D 12, submission boundaries do not imply any memory
  // barriers aside from an incoming host write (but not outgoing host read)
  // dependency.

  // Rechecks submission number and reclaims per-submission resources. Pass 0 as
  // the submission to await to simply check status, or pass
  // GetCurrentSubmission() to wait for all queue operations to be completed.
  void CheckSubmissionCompletionAndDeviceLoss(uint64_t await_submission);
  // If is_guest_command is true, a new full frame - with full cleanup of
  // resources and, if needed, starting capturing - is opened if pending (as
  // opposed to simply resuming after mid-frame synchronization). Returns
  // whether a submission is open currently and the device is not lost.
  bool BeginSubmission(bool is_guest_command);
  // If is_swap is true, a full frame is closed - with, if needed, cache
  // clearing and stopping capturing. Returns whether the submission was done
  // successfully, if it has failed, leaves it open.
  bool EndSubmission(bool is_swap);
  void SubmissionThread();
  // Queues the closed submission for the thread. False leaves everything for
  // EndSubmission to fail with.
  bool HandOverSubmission(const CommandBuffer& command_buffer, uint64_t submission);
  // Returns once the thread has given the submission to the queue, or failed.
  void AwaitSubmissionThread(uint64_t submission);
  void ShutdownSubmissionThread();
  // With vulkan_present_on_submission_thread, the swap does not wait for the
  // thread to replay the frame: the presenter's publish step is queued behind
  // the frame, and the next swap waits for it only if it has not run.
  void DeferPresentStep(std::function<void()> step);
  void AwaitPresentSteps();
  bool AwaitAllQueueOperationsCompletion() {
    CheckSubmissionCompletionAndDeviceLoss(GetCurrentSubmission());
    return !submission_open_ && GetCompletedSubmission() + 1u >= GetCurrentSubmission();
  }
  // Keep primary-buffer-end submit behavior aligned with D3D12: only submit
  // when immediate submission is safe (no scratch buffer in use).
  bool CanEndSubmissionImmediately() const;

  void ClearTransientDescriptorPools();
  // At the end of a frame, applies a pending RequestDrawResolutionScale
  // request, recreating everything that depends on the draw resolution scale.
  void ApplyDrawResolutionScaleRequest();
  // Creates the texture cache and initializes the render target cache
  // (previously shut down) for the draw resolution scale, cleaning up if failed.
  bool CreateDrawResolutionScaleDependentCaches(uint32_t draw_resolution_scale_x,
                                                uint32_t draw_resolution_scale_y,
                                                RenderTargetCache::Path render_target_path);
  bool IssueCopy_ReadbackResolvePath();
  // Without readback_memexport_fast, copies the memexport ranges to the readback
  // buffer before the draw. Returns whether it did.
  bool IssueDraw_MemexportSnapshot();
  bool IssueDraw_MemexportReadbackFullPath(uint32_t total_size, bool snapshot_taken = false);
  bool IssueDraw_MemexportReadbackFastPath(uint32_t total_size);

  void SplitPendingBarrier();

  void DestroyScratchBuffer();

  // Query segments backend for both ZPD occlusion query reports and
  // VIZ visibility surveys & conditional rendering.
  //
  // vkCmdBeginQuery is only valid inside a render pass, so segments split at
  // pass end and resume at the next pass begin. If a report or survey starts
  // outside a pass, the segment waits for the next. FSI queries clear a
  // dedicated counter with vkCmdFillBuffer, so they may need to open before a
  // pass begins or split an active pass around the clear.
  void EnsureQueryResources() override;
  void ShutdownQueryResources() override {
    query_resolves_in_flight_.clear();
    active_query_index_ = UINT32_MAX;
    active_query_generation_ = 0;
    active_query_is_fsi_ = false;
    zpd_fsi_path_ = false;
    zpd_counter_index_force_update_ = true;
    if (host_query_pool_) {
      host_query_pool_->Shutdown();
    }
  }

  bool IsQueryPoolReady() const override;
  bool CanOpenQuery() const override;

  QueryOpenResult OpenQuery(bool can_close_submission) override;
  bool CloseQuery(ReportHandle report_handle, const VIZQueryHandle& viz,
                  uint64_t& out_submission) override;
  void PumpQueryResolves() override;
  bool AwaitQueryResolve(ReportHandle report_handle, uint64_t wait_for_submission) override;

  bool EnsureVIZPredicateBuffer();
  // Drains the queued predicate copies.
  void RecordVIZPredicateCopies();
  // Drains the queued copies if the draw's predicate is among them.
  VkBuffer BindVIZPredicate(VkDeviceSize& offset_out);
  void AwaitVIZQueryResolve(uint64_t wait_for_submission) override;
  void ShutdownVIZQueryResources() {
    viz_pending_copies_.clear();
    const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, viz_predicate_buffer_);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, viz_predicate_buffer_memory_);
    viz_predicate_buffer_failed_ = false;
  }
  struct ReadbackBuffer {
    VkBuffer buffers[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory memories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    void* mapped_data[2] = {nullptr, nullptr};
    uint32_t sizes[2] = {0, 0};
    uint64_t submission_written[2] = {0, 0};
    uint32_t written_size[2] = {0, 0};
    uint64_t copy_id[2] = {0, 0};
    uint32_t guest_copied_size = 0;
    uint32_t current_index = 0;
    uint64_t last_used_frame = 0;
    // The slot holds only some pieces of the destination (a full readback
    // copied in pieces): never read as a whole by a delayed readback.
    bool partial[2] = {false, false};
  };
  void EvictOldReadbackBuffers(std::unordered_map<uint64_t, ReadbackBuffer>& buffer_map);
  void RetireReadbackAllocation(VkBuffer buffer, VkDeviceMemory memory, bool mapped,
                                 uint64_t last_submission);
  void RetireReadbackSlot(ReadbackBuffer& readback, uint32_t index);
  struct RetiredReadbackAllocation {
    uint64_t submission;
    VkBuffer buffer;
    VkDeviceMemory memory;
  };
  std::deque<RetiredReadbackAllocation> retired_readback_allocations_;
  void ReclaimReadbackAllocations(uint64_t completed_submission);
  // Makes sure a slot of a resolve readback buffer exists, mapped, with at
  // least `size` bytes.
  bool EnsureReadbackBufferSlot(ReadbackBuffer& readback, uint32_t index, uint32_t size);
  // Records the copy of a resolve destination from the GPU's memory into a
  // readback buffer, ready for the host to read once the submission
  // completes. `length` is GetResolveReadbackLength's; at a draw resolution
  // scale the copy goes through a downscale of the scaled resolve buffer, with
  // texels of 1 << pixel_size_log2 bytes. `pieces` (offset, length within
  // the destination), when not null and the copy is unscaled: copy only
  // those, each to its own offset.
  bool RecordResolveReadbackCopy(
      uint32_t address, uint32_t length, uint32_t pixel_size_log2, bool is_scaled,
      VkBuffer target, uint64_t previous_write,
      const std::vector<std::pair<uint32_t, uint32_t>>* pieces = nullptr);
  void OrderReadbackSlotWrite(VkBuffer buffer, uint64_t previous_write);
  // The pieces of the current full readback (IssueCopy_ReadbackResolvePath).
  std::vector<std::pair<uint32_t, uint32_t>> readback_pieces_;
  static constexpr uint32_t kReadbackBufferSizeIncrement = 16 * 1024 * 1024;
  static constexpr size_t kMaxReadbackBuffers = 256;
  static constexpr uint64_t kReadbackBufferEvictionAgeFrames = 60;
  static inline uint32_t AlignReadbackBufferSize(uint32_t size) {
    if (size < 1 * 1024 * 1024) {
      return rex::align(size, 256u * 1024u);
    }
    if (size < 4 * 1024 * 1024) {
      return rex::align(size, 1u * 1024u * 1024u);
    }
    return rex::align(size, kReadbackBufferSizeIncrement);
  }
  static inline uint64_t MakeMemexportReadbackKey(uint32_t first_base_address_dwords,
                                                  uint32_t total_size) {
    return (uint64_t(first_base_address_dwords) << 32) | uint64_t(total_size);
  }
  struct ResolveDownscaleConstants {
    uint32_t scale_x;
    uint32_t scale_y;
    uint32_t pixel_size_log2;
    uint32_t tile_count;
    uint32_t source_offset_bytes;
    uint32_t half_pixel_offset;
  };
  bool EnsureSwapFxaaSourceImage(uint32_t width, uint32_t height);
  // Creates the SMAA intermediate images for the size and uploads the lookup
  // textures if needed. Must be called within an open submission.
  bool EnsureSwapSmaaResources(uint32_t width, uint32_t height);
  // Destroys the images in the range immediately or after their last usage.
  void DestroySwapSmaaImages(size_t first, size_t count, bool immediately);
  void DestroySwapFxaaSourceImage();

  void UpdateDynamicState(const draw_util::ViewportInfo& viewport_info, bool primitive_polygonal,
                          reg::RB_DEPTHCONTROL normalized_depth_control,
                          bool depth_bias_in_pixel_shader, bool window_offset_in_edram);
  void UpdateSystemConstantValues(
      bool primitive_polygonal,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      bool shader_32bit_index_dma, uint32_t compute_memexport_vertex_count,
      const draw_util::ViewportInfo& viewport_info, uint32_t used_texture_mask,
      reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
      const draw_util::HostDepthPolygonOffset* host_depth_polygon_offset,
      int32_t window_offset_tiles);
  bool UpdateBindings(const VulkanShader* vertex_shader, const VulkanShader* pixel_shader);
  // Allocates a descriptor set and fills one or two VkWriteDescriptorSet
  // structure instances (for images and samplers).
  // The descriptor set layout must be the one for the given is_vertex,
  // texture_count, sampler_count (from GetTextureDescriptorSetLayout - may be
  // already available at the moment of the call, no need to locate it again).
  // Returns how many VkWriteDescriptorSet structure instances have been
  // written, or 0 if there was a failure to allocate the descriptor set or no
  // bindings were requested.
  uint32_t WriteTransientTextureBindings(bool is_vertex, uint32_t texture_count,
                                         uint32_t sampler_count,
                                         VkDescriptorSetLayout descriptor_set_layout,
                                         const VkDescriptorImageInfo* texture_image_info,
                                         const VkDescriptorImageInfo* sampler_image_info,
                                         VkWriteDescriptorSet* descriptor_set_writes_out);
  // A texture descriptor set written earlier in this submission and frame with
  // the same layout, image views, image layouts and samplers, or VK_NULL_HANDLE
  // (then RememberTextureDescriptorSet stores the set written instead).
  VkDescriptorSet FindTextureDescriptorSet(bool is_vertex, uint32_t texture_count,
                                           uint32_t sampler_count,
                                           const VkDescriptorImageInfo* texture_image_info,
                                           const VkDescriptorImageInfo* sampler_image_info);
  void RememberTextureDescriptorSet(VkDescriptorSet set);

  bool device_lost_ = false;

  bool cache_clear_requested_ = false;

  // The graphics card's time by kind (vulkan_gpu_time, perf counter builds):
  // a ring of timestamp queries, used in submission order and freed in
  // completion order. Each submission has a start and an end timestamp, and
  // one where the section changed after commands of the old one were
  // recorded; the time up to each belongs to the section it ended. For
  // frame_stats_interval (any build) only the start and the end are written.
  void InitializeGpuTime();
  void ShutdownGpuTime();
  bool AllocateGpuTimeQuery(uint32_t& query_out);
  void BeginGpuTimeSubmission();
  void ReadGpuTimes();
  // The open submission's queries, for whichever thread records its command
  // buffer (recorded = false: not timed).
  GpuTimeRange GetGpuTimeRange() const;
  // Around the replay of the deferred commands: the reset of the range and
  // the start timestamp, then the end timestamp.
  void RecordGpuTimeStart(VkCommandBuffer command_buffer, const GpuTimeRange& range) const;
  void RecordGpuTimeEnd(VkCommandBuffer command_buffer, const GpuTimeRange& range) const;
  static constexpr uint32_t kGpuTimeQueries = 4096;
  VkQueryPool gpu_time_query_pool_ = VK_NULL_HANDLE;
  double gpu_time_ns_per_tick_ = 0.0;
  uint64_t gpu_time_valid_mask_ = 0;
  GpuSection gpu_section_ = GpuSection::kOther;
  // deferred_command_buffer_ main stream size at the last timestamp.
  size_t gpu_section_stream_mark_ = 0;
  uint32_t gpu_time_ring_next_ = 0;
  uint32_t gpu_time_ring_used_ = 0;
  struct GpuTimeMark {
    uint32_t query;
    GpuSection ended;
  };
  struct GpuTimeSubmission {
    uint64_t submission = 0;
    uint32_t first_query = 0;  // the ring range this submission took
    uint32_t query_count = 0;
    uint32_t start_query = 0, end_query = 0;
    GpuSection last = GpuSection::kOther;  // the section the end timestamp ends
    std::vector<GpuTimeMark> marks;
  };
  // vulkan_gpu_time in a perf counter build: the time by kind, for the
  // counters (otherwise only the totals for frame_stats_interval).
  bool gpu_time_for_counters_ = false;
  // gpu_time_current_ belongs to the open submission.
  bool gpu_time_recording_ = false;
  // frame_stats_interval: since the last CollectRendererFrameCounters.
  uint64_t stats_gpu_ticks_ = 0;
  uint64_t stats_submissions_ = 0;
  uint64_t stats_render_passes_ = 0;
  uint64_t stats_pipeline_binds_ = 0;
  // frame_stats_interval: IssueDraw's host ticks by phase since the last
  // CollectRendererFrameCounters, for comparing with the native renderer's
  // line on the same scene (its views, samplers, layouts and descriptors are
  // in descriptors here, UpdateBindings; its pass is barriers and the render
  // pass here).
  enum class DrawPhase : uint32_t {
    // Shader analysis, modifications, translations, memory export ranges.
    kShaders,
    // Primitive processing (indices).
    kIndices,
    // Vertex and memory export ranges requested in the shared memory.
    kVertexData,
    // TextureCache::RequestTextures (loads).
    kTextures,
    // RenderTargetCache::Update (EDRAM transfers, clears).
    kTargets,
    // ConfigurePipeline, the pipeline and its layout bound.
    kPipeline,
    // Query segment, viewport, dynamic state, system constants.
    kState,
    // UpdateBindings: constants, texture views, samplers, descriptor sets.
    kDescriptors,
    // Memory export snapshot, the shared memory barrier, barriers and the
    // render pass.
    kPass,
    // The draw recorded and what follows it.
    kRecord,
    kCount,
  };
  uint64_t stats_draw_phase_ticks_[size_t(DrawPhase::kCount)] = {};
  // One draw in kDrawPhaseSampleRate timed by phase (DrawPhaseTimer), its
  // ticks counted that many times.
  static constexpr uint32_t kDrawPhaseSampleRate = 8;
  uint32_t stats_draw_phase_sample_ = 0;
  GpuTimeSubmission gpu_time_current_;
  std::deque<GpuTimeSubmission> gpu_time_submitted_;
  std::vector<uint64_t> gpu_time_stamps_;  // reused by ReadGpuTimes

  // Render targets are cached for the whole session, one per EDRAM layout, and
  // at a high resolution scale they fill device memory. Frees those holding no
  // EDRAM data at a frame end when memory is nearly full
  // (vulkan_render_target_trim_percent).
  void TrimRenderTargetsIfNeeded();
  bool render_target_trim_requested_ = false;
  uint64_t render_target_trim_next_check_frame_ = 0;
  uint64_t render_target_trim_next_allowed_frame_ = 0;

  // Host shader types that guest shaders can be translated into - they can
  // access the shared memory (via vertex fetch, memory export, or manual index
  // buffer reading) and textures.
  VkPipelineStageFlags guest_shader_pipeline_stages_ = 0;
  VkShaderStageFlags guest_shader_vertex_stages_ = 0;

  std::vector<VkSemaphore> semaphores_free_;

  struct PendingQueryResolve {
    uint64_t submission = 0;
    uint32_t query_index = UINT32_MAX;
    uint32_t query_generation = 0;
    uint32_t scale_area = 1;
    bool fsi = false;
    bool hybrid = false;
    ReportHandle report_handle = kInvalidReportHandle;
    VIZQueryHandle viz;
  };
  uint32_t active_query_index_ = UINT32_MAX;
  uint32_t active_query_generation_ = 0;
  bool active_query_is_fsi_ = false;
  bool zpd_fsi_path_ = false;
  bool zpd_hybrid_supported_ = false;
  bool zpd_counter_index_force_update_ = true;
  std::deque<PendingQueryResolve> query_resolves_in_flight_;
  // Fallback buffer for ZPD counter descriptor binding 1.
  VkBuffer zpd_counter_sink_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory zpd_counter_sink_buffer_memory_ = VK_NULL_HANDLE;
  // Currently installed binding 1 buffer.
  VkBuffer zpd_counter_descriptor_buffer_ = VK_NULL_HANDLE;
  VkDeviceSize zpd_counter_descriptor_range_ = 0;

  ui::vulkan::VulkanGPUCompletionTimeline completion_timeline_;
  bool submission_open_ = false;
  // In case vkQueueSubmit fails after something like a successful
  // vkQueueBindSparse, to wait correctly on the next attempt.
  std::vector<VkSemaphore> current_submission_wait_semaphores_;
  std::vector<VkPipelineStageFlags> current_submission_wait_stage_masks_;
  std::deque<std::pair<uint64_t, VkSemaphore>> submissions_in_flight_semaphores_;

  static constexpr uint32_t kMaxFramesInFlight = 3;
  bool frame_open_ = false;
  // gpu_elide_unchanged_registers, read when a frame opens.
  bool elide_unchanged_registers_ = true;
  // Tracks whether any draw in the current frame was skipped because its
  // graphics pipeline was still being created, so the output is incomplete.
  bool frame_used_pending_pipeline_ = false;
  // One of those draws was depth-only or a full-screen pass, so the frame is
  // held whatever vulkan_async_skip_incomplete_frames_ms says.
  bool frame_pending_pipeline_must_hold_ = false;
  // Frames have been held back in a row since this time.
  bool incomplete_frames_held_ = false;
  std::chrono::steady_clock::time_point incomplete_frames_held_since_;
  // Guest frame index, since some transient resources can be reused across
  // submissions. Values updated in the beginning of a frame.
  uint64_t frame_current_ = 1;
  uint64_t frame_completed_ = 0;
  // Submission indices of frames that have already been submitted.
  uint64_t closed_frame_submissions_[kMaxFramesInFlight] = {};

  // <Submission where last used, resource>, sorted by the submission number.
  std::deque<std::pair<uint64_t, VkDeviceMemory>> destroy_memory_;
  std::deque<std::pair<uint64_t, VkBuffer>> destroy_buffers_;
  std::deque<std::pair<uint64_t, VkImageView>> destroy_image_views_;
  std::deque<std::pair<uint64_t, VkImage>> destroy_images_;
  std::deque<std::pair<uint64_t, VkFramebuffer>> destroy_framebuffers_;

  std::vector<CommandBuffer> command_buffers_writable_;
  std::deque<std::pair<uint64_t, CommandBuffer>> command_buffers_submitted_;
  DeferredCommandBuffer deferred_command_buffer_;

  std::unique_ptr<rex::thread::Thread> submission_thread_;
  std::mutex submission_thread_mutex_;
  std::condition_variable submission_thread_request_cond_;
  std::condition_variable submission_thread_done_cond_;
  std::deque<SubmissionJob> submission_thread_jobs_;
  std::vector<SubmissionJob> submission_thread_free_jobs_;
  bool submission_thread_shutdown_ = false;
  // The last submission the thread has handled (submitted, or failed to).
  std::atomic<uint64_t> submission_thread_submitted_{0};
  std::atomic<bool> submission_thread_failed_{false};
  // The presenter whose publish steps run on the thread, if any, the steps
  // queued so far (command processor thread) and those the thread has run.
  ui::Presenter* present_deferred_presenter_ = nullptr;
  uint64_t present_steps_queued_ = 0;
  std::atomic<uint64_t> present_steps_done_{0};

  std::vector<VkSparseMemoryBind> sparse_memory_binds_;
  std::vector<SparseBufferBind> sparse_buffer_binds_;
  // SparseBufferBind converted to VkSparseBufferMemoryBindInfo to this buffer
  // on submission (because pBinds should point to a place in std::vector, but
  // it may be reallocated).
  std::vector<VkSparseBufferMemoryBindInfo> sparse_buffer_bind_infos_temp_;
  VkPipelineStageFlags sparse_bind_wait_stage_mask_ = 0;

  // Temporary storage with reusable memory for creating descriptor set layouts.
  std::vector<VkDescriptorSetLayoutBinding> descriptor_set_layout_bindings_;
  // Temporary storage with reusable memory for writing image and sampler
  // descriptors.
  std::vector<VkDescriptorImageInfo> descriptor_write_image_info_;

  std::unique_ptr<ui::vulkan::VulkanUploadBufferPool> uniform_buffer_pool_;

  // Descriptor set layouts used by different shaders.
  VkDescriptorSetLayout descriptor_set_layout_empty_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_set_layout_constants_ = VK_NULL_HANDLE;
  std::array<VkDescriptorSetLayout, size_t(SingleTransientDescriptorLayout::kCount)>
      descriptor_set_layouts_single_transient_{};
  VkDescriptorSetLayout descriptor_set_layout_shared_memory_and_edram_ = VK_NULL_HANDLE;

  // Descriptor set layouts are referenced by pipeline_layouts_.
  std::unordered_map<TextureDescriptorSetLayoutKey, VkDescriptorSetLayout,
                     TextureDescriptorSetLayoutKey::Hasher>
      descriptor_set_layouts_textures_;
  // Pipeline layouts are referenced by VulkanPipelineCache.
  std::unordered_map<PipelineLayoutKey, PipelineLayout, PipelineLayoutKey::Hasher>
      pipeline_layouts_;

  // No specific reason for 32768, just the "too much" descriptor count from
  // Direct3D 12 PIX warnings.
  static constexpr uint32_t kLinkedTypeDescriptorPoolSetCount = 32768;
  static const VkDescriptorPoolSize kDescriptorPoolSizeUniformBufferDynamic;
  static const VkDescriptorPoolSize kDescriptorPoolSizeStorageBuffer;
  static const VkDescriptorPoolSize kDescriptorPoolSizeTextures[2];
  ui::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_uniform_buffer_;
  ui::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_storage_buffer_;
  std::deque<UsedSingleTransientDescriptor> single_transient_descriptors_used_;
  std::array<std::vector<VkDescriptorSet>, size_t(SingleTransientDescriptorLayout::kCount)>
      single_transient_descriptors_free_;
  // <Usage frame, set>.
  std::deque<std::pair<uint64_t, VkDescriptorSet>> constants_transient_descriptors_used_;
  std::vector<VkDescriptorSet> constants_transient_descriptors_free_;

  ui::vulkan::LinkedTypeDescriptorSetAllocator transient_descriptor_allocator_textures_;
  std::deque<UsedTextureTransientDescriptorSet> texture_transient_descriptor_sets_used_;
  std::unordered_map<TextureDescriptorSetLayoutKey, std::vector<VkDescriptorSet>,
                     TextureDescriptorSetLayoutKey::Hasher>
      texture_transient_descriptor_sets_free_;

  // Texture descriptor sets written in the current submission and frame, by
  // their contents, so a draw binding the same textures and samplers as an
  // earlier one (not only the one just before, which keeps its set anyway)
  // reuses that set instead of writing another (vulkan_reuse_texture_descriptors).
  // Cleared when the submission or the frame changes: image views and samplers
  // used in a submission are destroyed only after it completes, so a handle in
  // a set here still names the same object, and the sets themselves are
  // recycled only once their frame is done.
  struct TextureDescriptorSetReuse {
    uint32_t contents_offset;  // In texture_descriptor_reuse_contents_.
    uint32_t contents_count;
    VkDescriptorSet set;
  };
  std::unordered_multimap<uint64_t, TextureDescriptorSetReuse, rex::IdentityHasher<uint64_t>>
      texture_descriptor_reuse_;
  std::vector<uint64_t> texture_descriptor_reuse_contents_;
  // The contents of the set looked up last (FindTextureDescriptorSet).
  std::vector<uint64_t> texture_descriptor_reuse_key_;
  uint64_t texture_descriptor_reuse_key_hash_ = 0;
  uint64_t texture_descriptor_reuse_submission_ = UINT64_MAX;
  uint64_t texture_descriptor_reuse_frame_ = UINT64_MAX;

  std::unique_ptr<VulkanSharedMemory> shared_memory_;
  // Number of the bindings the shared memory is split into, for the render
  // target cache (also when reinitializing it for a different scale).
  uint32_t shared_memory_binding_count_ = 0;

  std::unique_ptr<VulkanPrimitiveProcessor> primitive_processor_;

  std::unique_ptr<VulkanRenderTargetCache> render_target_cache_;

  std::unique_ptr<VulkanQueryPool> host_query_pool_;

  VkBuffer viz_predicate_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory viz_predicate_buffer_memory_ = VK_NULL_HANDLE;
  bool viz_predicate_buffer_failed_ = false;
  struct PendingVIZCopy {
    uint32_t id;
    uint32_t query_index;
    bool fsi;
  };
  std::vector<PendingVIZCopy> viz_pending_copies_;

  std::unique_ptr<VulkanPipelineCache> pipeline_cache_;

  std::unique_ptr<VulkanTextureCache> texture_cache_;

  VkDescriptorPool shared_memory_and_edram_descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet shared_memory_and_edram_descriptor_set_;

  // Bytes 0x0...0x3FF - 256-entry gamma ramp table with B10G10R10X2 data (read
  // as R10G10B10X2 with swizzle).
  // Bytes 0x400...0x9FF - 128-entry PWL R16G16 gamma ramp (R - base, G - delta,
  // low 6 bits of each are zero, 3 elements per entry).
  // kMaxFramesInFlight pairs of gamma ramps if in host-visible memory and
  // uploaded directly, one otherwise.
  VkDeviceMemory gamma_ramp_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer gamma_ramp_buffer_ = VK_NULL_HANDLE;
  // kMaxFramesInFlight pairs, only when the gamma ramp buffer is not
  // host-visible.
  VkDeviceMemory gamma_ramp_upload_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer gamma_ramp_upload_buffer_ = VK_NULL_HANDLE;
  VkDeviceSize gamma_ramp_upload_memory_size_;
  uint32_t gamma_ramp_upload_memory_type_;
  // Mapping of either gamma_ramp_buffer_memory_ (if it's host-visible) or
  // gamma_ramp_upload_buffer_memory_ (otherwise).
  void* gamma_ramp_upload_mapping_;
  std::array<VkBufferView, 2 * kMaxFramesInFlight> gamma_ramp_buffer_views_{};
  // UINT32_MAX if outdated.
  uint32_t gamma_ramp_256_entry_table_current_frame_ = UINT32_MAX;
  uint32_t gamma_ramp_pwl_current_frame_ = UINT32_MAX;

  VkDescriptorSetLayout swap_descriptor_set_layout_sampled_image_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_combined_image_sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_storage_image_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_smaa_descriptor_set_layout_sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_smaa_descriptor_set_layout_sources_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout swap_descriptor_set_layout_uniform_texel_buffer_ = VK_NULL_HANDLE;

  // Descriptor pool for allocating descriptors needed for presentation, such as
  // the destination images and the gamma ramps.
  VkDescriptorPool swap_descriptor_pool_ = VK_NULL_HANDLE;
  // Interleaved 256-entry table and PWL texel buffer descriptors.
  // kMaxFramesInFlight pairs of gamma ramps if in host-visible memory and
  // uploaded directly, one otherwise.
  std::array<VkDescriptorSet, 2 * kMaxFramesInFlight> swap_descriptors_gamma_ramp_;
  // Sampled images.
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_source_;
  // Combined image sampler descriptors for FXAA.
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_fxaa_source_;
  // Storage image descriptors for the apply-gamma compute pass destination.
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_destination_storage_;
  // Separate storage image descriptors for the FXAA compute destination.
  std::array<VkDescriptorSet, kMaxFramesInFlight> swap_descriptors_fxaa_destination_storage_;

  VkSampler swap_sampler_linear_clamp_ = VK_NULL_HANDLE;

  VkPipelineLayout swap_apply_gamma_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout swap_apply_gamma_compute_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout swap_fxaa_pipeline_layout_ = VK_NULL_HANDLE;
  // Has no dependencies on specific pipeline stages on both ends to simplify
  // use in different scenarios with different pipelines - use explicit barriers
  // for synchronization.
  VkRenderPass swap_apply_gamma_render_pass_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_256_entry_table_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_pwl_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_fxaa_luma_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_256_entry_table_fxaa_luma_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_apply_gamma_compute_pwl_fxaa_luma_rb_swap_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_fxaa_pipeline_ = VK_NULL_HANDLE;
  VkPipeline swap_fxaa_extreme_pipeline_ = VK_NULL_HANDLE;
  VkPipelineLayout swap_smaa_pipeline_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, kSwapSmaaPassCount> swap_smaa_pipelines_{};
  VkDescriptorSet swap_smaa_descriptor_sampler_ = VK_NULL_HANDLE;
  // Per frame in flight and pass, written every frame like the FXAA ones.
  std::array<std::array<VkDescriptorSet, kSwapSmaaPassCount>, kMaxFramesInFlight>
      swap_smaa_descriptors_sources_{};
  std::array<std::array<VkDescriptorSet, kSwapSmaaPassCount>, kMaxFramesInFlight>
      swap_smaa_descriptors_destination_{};
  VkPipelineLayout resolve_downscale_pipeline_layout_ = VK_NULL_HANDLE;
  VkPipeline resolve_downscale_pipeline_ = VK_NULL_HANDLE;
  VkBuffer resolve_downscale_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory resolve_downscale_buffer_memory_ = VK_NULL_HANDLE;
  uint32_t resolve_downscale_buffer_size_ = 0;
  uint64_t resolve_downscale_last_submission_ = 0;

  VkImage swap_fxaa_source_image_ = VK_NULL_HANDLE;
  VkDeviceMemory swap_fxaa_source_image_memory_ = VK_NULL_HANDLE;
  VkImageView swap_fxaa_source_image_view_ = VK_NULL_HANDLE;
  uint32_t swap_fxaa_source_image_width_ = 0;
  uint32_t swap_fxaa_source_image_height_ = 0;
  uint64_t swap_fxaa_source_image_submission_ = 0;
  VkPipelineStageFlags swap_fxaa_source_stage_mask_ = 0;
  VkAccessFlags swap_fxaa_source_access_mask_ = 0;
  VkImageLayout swap_fxaa_source_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;

  std::array<VkImage, kSwapSmaaImageCount> swap_smaa_images_{};
  std::array<VkDeviceMemory, kSwapSmaaImageCount> swap_smaa_image_memory_{};
  std::array<VkImageView, kSwapSmaaImageCount> swap_smaa_image_views_{};
  uint32_t swap_smaa_image_width_ = 0;
  uint32_t swap_smaa_image_height_ = 0;
  // Last submission using any of the SMAA images.
  uint64_t swap_smaa_images_submission_ = 0;

  std::array<SwapFramebuffer, ui::vulkan::VulkanPresenter::kMaxActiveGuestOutputImageVersions>
      swap_framebuffers_;

  // Pending pipeline barriers.
  std::vector<VkBufferMemoryBarrier> pending_barriers_buffer_memory_barriers_;
  std::vector<VkImageMemoryBarrier> pending_barriers_image_memory_barriers_;
  struct PendingBarrier {
    VkPipelineStageFlags src_stage_mask = 0;
    VkPipelineStageFlags dst_stage_mask = 0;
    size_t buffer_memory_barriers_offset = 0;
    size_t image_memory_barriers_offset = 0;
  };
  std::vector<PendingBarrier> pending_barriers_;
  PendingBarrier current_pending_barrier_;

  // GPU-local scratch buffer.
  static constexpr VkDeviceSize kScratchBufferSizeIncrement = 16 * 1024 * 1024;
  VkDeviceMemory scratch_buffer_memory_ = VK_NULL_HANDLE;
  VkBuffer scratch_buffer_ = VK_NULL_HANDLE;
  VkDeviceSize scratch_buffer_size_ = 0;
  VkPipelineStageFlags scratch_buffer_last_stage_mask_ = 0;
  VkAccessFlags scratch_buffer_last_access_mask_ = 0;
  uint64_t scratch_buffer_last_usage_submission_ = 0;
  bool scratch_buffer_used_ = false;

  std::unordered_map<uint64_t, ReadbackBuffer> readback_buffers_;
  // readback_resolve_full_deferred: where each destination's last deferred
  // copy back went, by (physical address << 32 | length): its
  // readback_buffers_ key and slot.
  struct DeferredReadbackSlot {
    uint64_t buffer_key;
    uint32_t index;
    uint64_t copy_id;
  };
  uint64_t next_resolve_copy_id_ = 0;
  std::unordered_map<uint64_t, DeferredReadbackSlot> deferred_readback_slots_;
  std::unordered_map<uint64_t, ReadbackBuffer> memexport_readback_buffers_;

  // Persistently mapped buffer for the synchronous memexport readback, grown on
  // demand like D3D12's RequestReadbackBuffer instead of being allocated per
  // draw.
  VkBuffer memexport_full_readback_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memexport_full_readback_memory_ = VK_NULL_HANDLE;
  void* memexport_full_readback_mapping_ = nullptr;
  uint32_t memexport_full_readback_size_ = 0;
  uint64_t memexport_full_readback_submission_ = 0;
  bool RequestMemexportFullReadbackBuffer(uint32_t size, bool preserve_snapshot = false);
  void ReadMemexportRanges(const void* readback_mapping,
                           const void* snapshot_mapping = nullptr);

  // The current dynamic state of the graphics pipeline bind point. Note that
  // binding any pipeline to the bind point with static state (even if it's
  // unused, like depth bias being disabled, but the values themselves still not
  // declared as dynamic in the pipeline) invalidates such dynamic state.
  draw_util::ViewportCache viewport_cache_;
  // The rendering GPU is integrated (the automatic frame queue depth).
  bool integrated_gpu_ = false;
  VkViewport dynamic_viewport_;
  VkRect2D dynamic_scissor_;
  // Dynamic fixed-function depth bias, blend constants, stencil state are
  // applicable only to the render target implementations where they are
  // actually involved.
  float dynamic_depth_bias_constant_factor_;
  float dynamic_depth_bias_slope_factor_;
  float dynamic_blend_constants_[4];
  // The stencil values are pre-initialized (to D3D11_DEFAULT_STENCIL_*, and the
  // initial values for front and back are the same for portability subset
  // safety) because they're updated conditionally to avoid changing the back
  // face values when stencil is disabled and the primitive type is changed
  // between polygonal and non-polygonal.
  uint32_t dynamic_stencil_compare_mask_front_ = UINT8_MAX;
  uint32_t dynamic_stencil_compare_mask_back_ = UINT8_MAX;
  uint32_t dynamic_stencil_write_mask_front_ = UINT8_MAX;
  uint32_t dynamic_stencil_write_mask_back_ = UINT8_MAX;
  uint32_t dynamic_stencil_reference_front_ = 0;
  uint32_t dynamic_stencil_reference_back_ = 0;
  bool dynamic_viewport_update_needed_;
  bool dynamic_scissor_update_needed_;
  bool dynamic_depth_bias_update_needed_;
  bool dynamic_blend_constants_update_needed_;
  bool dynamic_stencil_compare_mask_front_update_needed_;
  bool dynamic_stencil_compare_mask_back_update_needed_;
  bool dynamic_stencil_write_mask_front_update_needed_;
  bool dynamic_stencil_write_mask_back_update_needed_;
  bool dynamic_stencil_reference_front_update_needed_;
  bool dynamic_stencil_reference_back_update_needed_;

  // Currently used samplers.
  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>> current_samplers_vertex_;
  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>> current_samplers_pixel_;

  // Cache render pass currently started in the command buffer with the
  // framebuffer. For dynamic rendering, current_render_pass_ is VK_NULL_HANDLE
  // but in_render_pass_ is true.
  VkRenderPass current_render_pass_;
  const VulkanRenderTargetCache::Framebuffer* current_framebuffer_;
  // With dynamic rendering, a transfer pass and a draw pass into the same
  // framebuffer differ only in their attachments (the transfer binds just the
  // destination, through an ownership transfer view whose format may be an
  // integer one), so the framebuffer alone can't tell whether the open pass is
  // the one needed. The transfer destination view, VK_NULL_HANDLE for a draw
  // pass.
  VkImageView current_transfer_dest_view_ = VK_NULL_HANDLE;
  bool in_render_pass_ = false;

  // Upload hoisting (CanHoistSharedMemoryUpload): whether the current render
  // pass takes hoisted commands, its hoist point in the deferred command
  // buffer, and the shared memory pages its draws read (a bit per page, in
  // 64-page words that only count if their serial is the render pass's, so
  // nothing needs clearing between render passes).
  bool hoist_render_pass_ = false;
  size_t hoist_point_ = 0;
  uint64_t hoist_render_pass_serial_ = 0;
  std::vector<uint64_t> hoist_read_pages_;
  std::vector<uint64_t> hoist_read_pages_serial_;

  // Currently bound graphics pipeline, either from the pipeline cache (with
  // potentially deferred creation - current_external_graphics_pipeline_ is
  // VK_NULL_HANDLE in this case) or a non-Xenos one
  // (current_guest_graphics_pipeline_ is VK_NULL_HANDLE in this case).
  // TODO(Triang3l): Change to a deferred compilation handle.
  VkPipeline current_guest_graphics_pipeline_;
  VkPipeline current_external_graphics_pipeline_;
  VkPipeline current_external_compute_pipeline_;

  // Pipeline layout of the current guest graphics pipeline.
  const PipelineLayout* current_guest_graphics_pipeline_layout_;
  // The bindings are VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, so the infos
  // describe only the pool page and the size - the offset within the page is
  // passed when binding and the info offset stays 0.
  VkDescriptorBufferInfo
      current_constant_buffer_infos_[SpirvShaderTranslator::kConstantBufferCount]{};
  uint32_t current_constant_buffer_dynamic_offsets_[SpirvShaderTranslator::kConstantBufferCount]{};
  // Whether up-to-date data has been written to constant (uniform) buffers, and
  // the buffer infos in current_constant_buffer_infos_ point to them.
  uint32_t current_constant_buffers_up_to_date_;
  VkDescriptorSet current_graphics_descriptor_sets_[SpirvShaderTranslator::kDescriptorSetCount];
  // Whether descriptor sets in current_graphics_descriptor_sets_ point to
  // up-to-date data.
  uint32_t current_graphics_descriptor_set_values_up_to_date_;
  // Whether the descriptor sets currently bound to the command buffer - only
  // low bits for the descriptor set layouts that remained the same are kept
  // when changing the pipeline layout. May be out of sync with
  // current_graphics_descriptor_set_values_up_to_date_, but should be ensured
  // to be a subset of it at some point when it becomes important; bits for
  // non-existent descriptor set layouts may also be set, but need to be ignored
  // when they start to matter.
  uint32_t current_graphics_descriptor_sets_bound_up_to_date_;
  static_assert(SpirvShaderTranslator::kDescriptorSetCount <=
                    sizeof(current_graphics_descriptor_set_values_up_to_date_) * CHAR_BIT,
                "Bit fields storing descriptor set validity must be large enough");
  static_assert(SpirvShaderTranslator::kDescriptorSetCount <=
                    sizeof(current_graphics_descriptor_sets_bound_up_to_date_) * CHAR_BIT,
                "Bit fields storing descriptor set validity must be large enough");
  // For reusing the texture/sampler descriptor sets across draws while their
  // contents stay valid - the shaders and the samplers the currently valid
  // texture descriptor sets were written for (texture image view changes are
  // tracked separately via VulkanTextureCache::texture_bindings_changed).
  const VulkanShader* current_textures_vertex_shader_ = nullptr;
  const VulkanShader* current_textures_pixel_shader_ = nullptr;
  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>>
      current_written_samplers_vertex_;
  std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>>
      current_written_samplers_pixel_;

  // Float constant usage masks of the last draw call.
  uint64_t current_float_constant_map_vertex_[4];
  uint64_t current_float_constant_map_pixel_[4];

  // System shader constants.
  SpirvShaderTranslator::SystemConstants system_constants_;

  // Temporary storage for memexport stream constants used in the draw.
  std::vector<draw_util::MemExportRange> memexport_ranges_;
};

}  // namespace rex::graphics::vulkan
