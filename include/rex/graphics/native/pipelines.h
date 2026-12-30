/**
 * @file        graphics/native/pipelines.h
 * @brief       Native renderer: descriptor set layouts, draw render passes and pipelines
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              The layouts are the SDK's SPIR-V translator's; pipeline creation follows the
 *              SDK's VulkanPipelineCache::EnsurePipelineCreated for host render targets
 *              (Xenia, Copyright 2022 Ben Vanik, BSD license).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/native/draw_state.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::native {

class Submitter;

// Everything a draw's pipeline is made of, created on first use. Ordinary
// pipelines are kept until shutdown. Pipelines can be created by background threads
// (async_shader_compilation, as the SDK's backends): the draw that needs one
// still being created waits up to a given time, then is skipped. Everything
// else is on the command processor thread. (A pipeline storage is milestone
// N7.)
//
// With VK_EXT_graphics_pipeline_library (native_pipeline_libraries) the
// translated shaders are also compiled on their own, before the pipelines they
// will be in are known. A draw whose pipeline isn't there gets one linked from
// them, in microseconds, and draws with it until the background threads have
// created the ordinary one.
class Pipelines {
 public:
  Pipelines() = default;
  Pipelines(const Pipelines&) = delete;
  Pipelines& operator=(const Pipelines&) = delete;
  ~Pipelines();

  // Before Initialize: set 0 also has the vertex shaders' object motion
  // capture buffer (SpirvShaderTranslator::kMotionCaptureBinding).
  void SetMotionCaptureBinding(bool enabled) { motion_capture_binding_ = enabled; }
  bool motion_capture_binding() const { return motion_capture_binding_; }
  void SetDepthBoundsBinding(bool enabled) { depth_bounds_binding_ = enabled; }
  bool depth_bounds_binding() const { return depth_bounds_binding_; }
  bool Initialize(Submitter& submitter);
  // The caller has waited for the GPU.
  void Shutdown();

  // The translator's sets: 0 the shared memory (shared_memory_binding_count
  // storage buffers), 1 the five constant buffers (dynamic), 2 and 3 the
  // vertex and pixel shader textures with their samplers after them.
  uint32_t shared_memory_binding_count() const { return shared_memory_binding_count_; }
  VkDescriptorSetLayout shared_memory_set_layout() const { return shared_memory_set_layout_; }
  VkDescriptorSetLayout constants_set_layout() const { return constants_set_layout_; }
  VkDescriptorSetLayout empty_set_layout() const { return empty_set_layout_; }
  // The empty layout without bindings. A push descriptor layout for the pixel
  // shader's where PixelTexturesPushed.
  VkDescriptorSetLayout GetTextureSetLayout(bool vertex, uint32_t texture_count,
                                            uint32_t sampler_count);
  // The pixel shader's textures and samplers are pushed into the command
  // buffer (VK_KHR_push_descriptor, native_push_descriptors) rather than
  // written into a descriptor set: when there are any and the device takes
  // that many. Only one set of a pipeline layout may be pushed.
  bool PixelTexturesPushed(uint32_t texture_count, uint32_t sampler_count) const {
    return push_descriptors_ && (texture_count || sampler_count) &&
           texture_count + sampler_count <= max_push_descriptors_;
  }

  struct Layout {
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout textures_vertex = VK_NULL_HANDLE;
    VkDescriptorSetLayout textures_pixel = VK_NULL_HANDLE;
    // textures_pixel is a push descriptor layout (PixelTexturesPushed).
    bool textures_pixel_pushed = false;
    // With libraries_enabled: what the shader libraries are created with, the
    // textures of the other stage left out.
    VkPipelineLayout vertex_library_layout = VK_NULL_HANDLE;
    VkPipelineLayout pixel_library_layout = VK_NULL_HANDLE;
  };
  // nullptr on failure.
  const Layout* GetLayout(uint32_t vertex_textures, uint32_t vertex_samplers,
                          uint32_t pixel_textures, uint32_t pixel_samplers);

  // A draw's attachments: colour formats by render target index
  // (VK_FORMAT_UNDEFINED when not attached), the depth format (or undefined).
  struct RenderPassKey {
    VkFormat color[xenos::kMaxColorRenderTargets] = {};
    VkFormat depth = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  };
  // Attachments in the order colour (by render target index), then depth;
  // loaded and stored in their attachment layouts; none for draws only
  // exporting to memory. VK_NULL_HANDLE on failure.
  VkRenderPass GetRenderPass(const RenderPassKey& key);

  // VK_NULL_HANDLE if it can't be created (logged once per pipeline, not
  // retried) or, with pending_out set, while a background thread creates it.
  // pixel_shader may be VK_NULL_HANDLE (depth only). allow_async: a new
  // pipeline goes to the background threads (else it is created here, and one
  // already there is waited for); wait_ms: how long to wait for one being
  // created before giving up for this draw.
  // Tessellated: tessellation_vertex_shader and tessellation_control_shader
  // (GetTessellation*Shader) run before vertex_shader, the guest's translated
  // as the evaluation shader; VK_NULL_HANDLE both otherwise.
  // With a variant budget, only enqueue low-priority background work, and
  // consume the budget only for previously unseen pipelines. warmup: made
  // ahead (stored pipelines at the start), after everything else unless a
  // draw asks for it.
  VkPipeline GetPipeline(VkShaderModule vertex_shader, VkShaderModule pixel_shader,
                         VkShaderModule tessellation_vertex_shader,
                         VkShaderModule tessellation_control_shader,
                         const RenderPassKey& render_pass_key, const Layout& layout,
                         const PipelineState& state, bool allow_async, uint32_t wait_ms,
                         bool& pending_out, bool* requested_first_out = nullptr,
                         uint32_t* variant_budget = nullptr, bool warmup = false);

  // Whether shaders are compiled into libraries.
  bool libraries_enabled() const { return libraries_enabled_; }
  // The shaders into libraries in the background, after everything else, for
  // draws whose pipelines aren't known yet. Either may be VK_NULL_HANDLE; the
  // layout is of the ones given, the state only used for the vertex shader's.
  // Those of a lower rank are compiled first. Nothing without
  // libraries_enabled.
  void PrepareLibraries(VkShaderModule vertex_shader, VkShaderModule pixel_shader,
                        const RenderPassKey& render_pass_key, const Layout& layout,
                        const PipelineState& state, uint32_t rank = 0);
  // Libraries asked for with PrepareLibraries and not created yet. Any thread.
  uint32_t libraries_left() const { return libraries_left_.load(std::memory_order_relaxed); }
  // All the background threads may work, on libraries too (the title waits for
  // them behind a loading screen), or only as many as leave the game its
  // processor time, half of those on libraries. Any thread.
  void SetBoost(bool boost);
  // Pipelines linked for draws so far, each replaced by an ordinary one later.
  uint32_t linked_pipeline_count() const { return linked_pipeline_count_; }

  // The caller has stopped using this variant module and all of its draws
  // have completed on the GPU. Returns false if a worker still needs it.
  // Erases the module's pipeline keys before the module handle can be reused.
  // Only for modules whose pipelines were all requested with a variant budget.
  bool RetireTextureVariant(VkShaderModule module, uint32_t& retired_pipelines);

  // Until no pipeline is being created or waits to be.
  void AwaitIdle();
  // Whether none is, now.
  bool IsIdle();
  // Warm-up pipelines not created yet.
  uint32_t warmup_left() const { return warmup_left_.load(std::memory_order_relaxed); }
  // When the last of them was.
  std::chrono::steady_clock::time_point warmup_end() const {
    return warmup_end_.load(std::memory_order_relaxed);
  }
  // At exit: the warm-up not started is dropped, leaving the processor to the
  // cache save. Its entries are forgotten (a later draw creates the pipeline
  // again). On the thread calling GetPipeline.
  void DropWarmup();
  // The driver's pipeline cache: its data, and a new one from stored data
  // (once no pipeline is being created; what the old one held is dropped).
  // Without await_idle, what is created so far (Vulkan synchronizes the cache
  // internally), from any thread while the cache isn't replaced or destroyed.
  // Stored data from another GPU or driver (its header) starts an empty one:
  // ReplacePipelineCache returns whether the data was used.
  bool GetPipelineCacheData(std::vector<uint8_t>& data_out,
                            size_t max_size = std::numeric_limits<size_t>::max(),
                            size_t* cache_size_out = nullptr, bool await_idle = true);
  bool ReplacePipelineCache(const std::vector<uint8_t>& data);
  // Until the next ReplacePipelineCache.
  VkPipelineCache pipeline_cache() const { return pipeline_cache_; }

  // Tessellation (the device's tessellationShader): the host stages before the
  // guest's vertex shader (vulkan/tessellation_shaders.h), compiled on first
  // use and kept; VK_NULL_HANDLE if not supported or on failure.
  bool tessellation_supported() const { return tessellation_supported_; }
  VkShaderModule GetTessellationVertexShader(bool adaptive);
  VkShaderModule GetTessellationControlShader(Shader::HostVertexShaderType host_vertex_shader_type,
                                              xenos::TessellationMode tessellation_mode);

  // Requested so far (created, being created or failed).
  uint32_t pipeline_count() const { return uint32_t(pipelines_.size()); }
  // Monotonic creation requests, for detecting changes even when transient
  // variants have been retired since the last driver-cache save.
  uint64_t pipeline_request_count() const { return pipeline_request_count_; }

  // The device's abilities for the draw state, filled at Initialize.
  const DrawStateCaps& caps() const { return caps_; }

 private:
  struct PipelineKey {
    VkShaderModule vertex_shader;
    VkShaderModule pixel_shader;
    VkShaderModule tessellation_vertex_shader;
    VkShaderModule tessellation_control_shader;
    VkRenderPass render_pass;
    VkPipelineLayout pipeline_layout;
    // GetStaticPipelineState.
    PipelineState state;
    // VkGraphicsPipelineLibraryFlagBitsEXT: a library with this part of a
    // pipeline (GetLibraryKey); 0: a complete one.
    uint8_t library_part;
    // Explicit, so the key has no implicit padding to compare or hash.
    uint8_t padding[8 - (sizeof(PipelineState) + 1) % 8];
  };
  struct KeyHasher {
    size_t operator()(const PipelineKey& key) const;
  };
  struct KeyEqual {
    bool operator()(const PipelineKey& a, const PipelineKey& b) const;
  };
  // Thread-safe: reads only the key, the device and the pipeline cache (which
  // Vulkan synchronizes internally).
  VkPipeline CreatePipeline(const PipelineKey& key, const RenderPassKey& render_pass_key) const;

  // A pipeline, filled once: by the command processor thread or a worker.
  struct Entry {
    std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
    std::atomic<bool> done{false};
    // Command processor-owned budget, restored on runtime variant retirement.
    uint32_t* variant_budget = nullptr;
    // Waiting in warmup_jobs_ or library_jobs_ (under jobs_mutex_).
    bool made_ahead_queued = false;
    // Drawn with until `pipeline` is there. Command processor thread only.
    VkPipeline linked = VK_NULL_HANDLE;
    bool link_failed = false;
  };
  struct Job {
    PipelineKey key;
    RenderPassKey render_pass_key;
    Entry* entry;
    // In warmup_left_, libraries_left_.
    bool warmup = false;
    bool library_ahead = false;
    // Of those in library_jobs_.
    uint32_t rank = 0;
  };
  using EntryMap = std::unordered_map<PipelineKey, std::unique_ptr<Entry>, KeyHasher, KeyEqual>;
  void WorkerMain();
  // Under jobs_mutex_: the queue to take the next job from, or nullptr.
  std::deque<Job>* GetQueueForWorker();
  void RunJob(const Job& job);
  bool ClaimQueuedJob(Entry* entry);
  void StopWorkers();
  // A draw needs something still waiting among what is made ahead: ahead of
  // the others needed now, or of the variants for a variant.
  void PromoteMadeAhead(Entry* entry, bool variant);
  // Until the entry is done, for up to wait_ms; the job is taken over from its
  // queue instead when it must be waited for anyway.
  bool AwaitEntry(Entry* entry, uint32_t wait_ms);

  VkPipelineLayout GetPipelineLayout(VkDescriptorSetLayout textures_vertex,
                                     VkDescriptorSetLayout textures_pixel);
  // The key of the library with this part of a complete pipeline: only what
  // the part is made of.
  static PipelineKey GetLibraryKey(const PipelineKey& key, const Layout& layout,
                                   VkGraphicsPipelineLibraryFlagBitsEXT part);
  // The library, queued if it isn't there: with the pipelines draws need now,
  // or after everything else, by rank.
  Entry* RequestLibrary(const PipelineKey& library_key, const RenderPassKey& render_pass_key,
                        bool ahead, uint32_t rank = 0);
  // Created here if it isn't there: those without shaders.
  VkPipeline GetSmallLibrary(const PipelineKey& library_key, const RenderPassKey& render_pass_key);
  // Whether the pipeline can be linked now, or after compiling only its vertex
  // shader where the draw may wait for that.
  bool CanLink(const PipelineKey& key, const Layout& layout, bool allow_async) const;
  // VK_NULL_HANDLE with pending_out set while its vertex shader is compiled,
  // otherwise if it failed.
  VkPipeline LinkPipeline(const PipelineKey& key, const RenderPassKey& render_pass_key,
                          const Layout& layout, uint32_t wait_ms, bool& pending_out);

  Submitter* submitter_ = nullptr;
  uint32_t shared_memory_binding_count_ = 1;
  bool motion_capture_binding_ = false;
  bool depth_bounds_binding_ = false;
  // The stages the guest's vertex shader runs in (also as the tessellation
  // evaluation shader where the device can), and every guest-facing stage.
  bool tessellation_supported_ = false;
  bool libraries_enabled_ = false;
  // PixelTexturesPushed.
  bool push_descriptors_ = false;
  uint32_t max_push_descriptors_ = 0;
  VkShaderStageFlags guest_vertex_stages_ = VK_SHADER_STAGE_VERTEX_BIT;
  VkShaderStageFlags guest_stages_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  // Tessellation: the host vertex shaders (indexed, adaptive) and the
  // control shaders by host vertex shader type << 2 | tessellation mode.
  bool tessellation_vertex_shader_attempted_[2] = {};
  VkShaderModule tessellation_vertex_shaders_[2] = {};
  std::unordered_map<uint32_t, VkShaderModule> tessellation_control_shaders_;
  VkDescriptorSetLayout empty_set_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout shared_memory_set_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout constants_set_layout_ = VK_NULL_HANDLE;
  // By texture count | sampler count << 16 | vertex << 32.
  std::unordered_map<uint64_t, VkDescriptorSetLayout> texture_set_layouts_;
  // By the four counts, 16 bits each.
  std::unordered_map<uint64_t, std::unique_ptr<Layout>> layouts_;
  // By the texture set layouts, VK_NULL_HANDLE for a stage left out.
  std::map<std::pair<VkDescriptorSetLayout, VkDescriptorSetLayout>, VkPipelineLayout>
      pipeline_layouts_;
  // By a hash of the key, collisions checked on the key.
  std::unordered_multimap<uint64_t, std::pair<RenderPassKey, VkRenderPass>> render_passes_;
  VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
  // The map on the command processor thread only; the entries are written by
  // whoever creates them.
  EntryMap pipelines_;
  // The same for the parts of pipelines (PipelineKey::library_part).
  EntryMap libraries_;
  uint32_t linked_pipeline_count_ = 0;
  // The keys in pipelines_ (stable while there) made with a variant budget, by
  // pixel shader module, so retiring one doesn't look through every pipeline.
  std::unordered_map<VkShaderModule, std::vector<const PipelineKey*>> variant_pipelines_;
  uint64_t pipeline_request_count_ = 0;

  static constexpr uint32_t kMaxWorkers = 24;
  static constexpr uint32_t kMaxWorkersInPlay = 8;
  std::vector<std::thread> workers_;
  std::mutex jobs_mutex_;
  std::condition_variable jobs_cv_;
  // Taken in this order: what draws need, the variants and what replaces linked
  // pipelines, then the stored pipelines made ahead at the start (which a cold
  // driver cache can keep busy for minutes), then the libraries, by a limited
  // number of threads.
  std::deque<Job> jobs_;
  std::deque<Job> variant_jobs_;
  std::deque<Job> warmup_jobs_;
  std::deque<Job> library_jobs_;
  uint32_t library_jobs_running_ = 0;
  bool boost_ = false;
  std::atomic<uint32_t> libraries_left_{0};
  std::atomic<uint32_t> warmup_left_{0};
  std::atomic<std::chrono::steady_clock::time_point> warmup_end_{};
  // Jobs taken by a worker and not done yet; idle_cv_ notified when a worker
  // finishes one.
  uint32_t jobs_running_ = 0;
  std::condition_variable idle_cv_;
  bool workers_exit_ = false;
  // Notified whenever a worker finishes one.
  std::mutex done_mutex_;
  std::condition_variable done_cv_;
  DrawStateCaps caps_;
};

}  // namespace rex::graphics::native
