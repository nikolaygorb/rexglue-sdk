/**
 * @file        graphics/native/pipelines.cpp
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

#include <rex/graphics/native/pipelines.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/native/submission.h>
#include <rex/graphics/util/pipeline_wait.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/vulkan/glsl_compile.h>
#include <rex/graphics/vulkan/pipeline_cache_file.h>
#include <rex/graphics/vulkan/tessellation_shaders.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_BOOL(native_push_descriptors, true, "GPU",
                    "Native renderer: the pixel shader's textures and samplers are pushed into "
                    "the command buffer (VK_KHR_push_descriptor) instead of written into a "
                    "descriptor set for each new combination; off: descriptor sets. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(native_extended_dynamic_state, true, "GPU",
                    "Native renderer: face culling, depth and stencil tests are set with commands "
                    "instead of being a part of each pipeline, so fewer pipelines are compiled. "
                    "Needs Vulkan 1.3. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(native_pipeline_libraries, true, "GPU",
                    "Native renderer: shaders are compiled on their own when the game loads them, "
                    "and a new combination of them is linked at its first draw instead of being "
                    "compiled. Needs VK_EXT_graphics_pipeline_library and "
                    "native_extended_dynamic_state. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::graphics::native {

namespace util = ui::vulkan::util;

namespace {

uint64_t HashRenderPassKey(const Pipelines::RenderPassKey& key) {
  return XXH3_64bits(&key, sizeof(key));
}

}  // namespace

static_assert(sizeof(Pipelines::RenderPassKey) ==
                  sizeof(VkFormat) * (xenos::kMaxColorRenderTargets + 1) +
                      sizeof(VkSampleCountFlagBits),
              "RenderPassKey is compared and hashed as memory");

size_t Pipelines::KeyHasher::operator()(const PipelineKey& key) const {
  return size_t(XXH3_64bits(&key, sizeof(key)));
}

bool Pipelines::KeyEqual::operator()(const PipelineKey& a, const PipelineKey& b) const {
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}

Pipelines::~Pipelines() {
  Shutdown();
}

bool Pipelines::Initialize(Submitter& submitter) {
  submitter_ = &submitter;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter.vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& properties = vulkan_device->properties();

  caps_.fill_mode_non_solid = properties.fillModeNonSolid;
  caps_.depth_clamp = properties.depthClamp;
  caps_.constant_alpha_color_blend_factors = properties.constantAlphaColorBlendFactors;
  caps_.separate_stencil_mask_ref = properties.separateStencilMaskRef;
  // The guest's vertex shader also runs as the tessellation evaluation
  // shader, after the host's vertex and control shaders (which read the
  // system constants), where the device has tessellation.
  tessellation_supported_ = properties.tessellationShader;
  guest_vertex_stages_ = VK_SHADER_STAGE_VERTEX_BIT;
  guest_stages_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  if (tessellation_supported_) {
    guest_vertex_stages_ |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    guest_stages_ |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
                     VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
  }
#if REX_PLATFORM_MAC
  caps_.strip_restart_always = true;
#endif
  caps_.extended_dynamic_state =
      properties.extendedDynamicState && REXCVAR_GET(native_extended_dynamic_state);
  // Without the dynamic state a library would be of one state, and rarely the
  // one drawn with.
  libraries_enabled_ = properties.graphicsPipelineLibrary && caps_.extended_dynamic_state &&
                       REXCVAR_GET(native_pipeline_libraries);
  REXGPU_INFO("Native renderer: extended dynamic state {}, pipeline libraries {}",
              caps_.extended_dynamic_state ? "on" : "off", libraries_enabled_ ? "on" : "off");
  push_descriptors_ = REXCVAR_GET(native_push_descriptors) &&
                      vulkan_device->extensions().ext_KHR_push_descriptor &&
                      dfn.vkCmdPushDescriptorSetKHR != nullptr;
  max_push_descriptors_ = push_descriptors_ ? properties.maxPushDescriptors : 0;

  // As the translator splits the 512 MB (its Features read the same limit).
  shared_memory_binding_count_ =
      uint32_t(1) << SpirvShaderTranslator::GetSharedMemoryStorageBufferCountLog2(
          properties.maxStorageBufferRange);

  VkDescriptorSetLayoutCreateInfo layout_info = {};
  layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_info, nullptr, &empty_set_layout_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create the empty descriptor set layout");
    return false;
  }

  VkDescriptorSetLayoutBinding shared_memory_binding = {};
  shared_memory_binding.binding = 0;
  shared_memory_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  shared_memory_binding.descriptorCount = shared_memory_binding_count_;
  shared_memory_binding.stageFlags = guest_stages_;
  VkDescriptorSetLayoutBinding shared_memory_bindings[3] = {shared_memory_binding, {}, {}};
  uint32_t shared_binding_count = 1;
  if (motion_capture_binding_) {
    // Object motion: the vertex shaders' position capture.
    VkDescriptorSetLayoutBinding& binding = shared_memory_bindings[shared_binding_count++];
    binding.binding = SpirvShaderTranslator::kMotionCaptureBinding;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  }
  if (depth_bounds_binding_) {
    VkDescriptorSetLayoutBinding& binding = shared_memory_bindings[shared_binding_count++];
    binding.binding = SpirvShaderTranslator::kNativeDepthBoundsBinding;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  layout_info.bindingCount = shared_binding_count;
  layout_info.pBindings = shared_memory_bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_info, nullptr, &shared_memory_set_layout_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create the shared memory descriptor set layout");
    return false;
  }

  std::array<VkDescriptorSetLayoutBinding, SpirvShaderTranslator::kConstantBufferCount>
      constant_bindings = {};
  for (uint32_t i = 0; i < SpirvShaderTranslator::kConstantBufferCount; ++i) {
    constant_bindings[i].binding = i;
    constant_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    constant_bindings[i].descriptorCount = 1;
    constant_bindings[i].stageFlags = guest_stages_;
  }
  constant_bindings[SpirvShaderTranslator::kConstantBufferFloatVertex].stageFlags =
      guest_vertex_stages_;
  constant_bindings[SpirvShaderTranslator::kConstantBufferFloatPixel].stageFlags =
      VK_SHADER_STAGE_FRAGMENT_BIT;
  layout_info.bindingCount = uint32_t(constant_bindings.size());
  layout_info.pBindings = constant_bindings.data();
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_info, nullptr, &constants_set_layout_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create the constants descriptor set layout");
    return false;
  }

  VkPipelineCacheCreateInfo pipeline_cache_info = {};
  pipeline_cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  if (dfn.vkCreatePipelineCache(device, &pipeline_cache_info, nullptr, &pipeline_cache_) !=
      VK_SUCCESS) {
    // Pipelines are made without one.
    pipeline_cache_ = VK_NULL_HANDLE;
  }

  // Background creation: 3/4 of the logical processors (as the SDK's D3D11
  // backend), at least 1. At most kMaxWorkersInPlay at once unless boosted.
  uint32_t hardware_threads = std::max(std::thread::hardware_concurrency(), 1u);
  uint32_t worker_count = std::clamp(hardware_threads * 3 / 4, 1u, kMaxWorkers);
  workers_exit_ = false;
  for (uint32_t i = 0; i < worker_count; ++i) {
    workers_.emplace_back([this]() { WorkerMain(); });
  }
  return true;
}

void Pipelines::WorkerMain() {
  while (true) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(jobs_mutex_);
      std::deque<Job>* queue = nullptr;
      jobs_cv_.wait(lock, [&]() {
        queue = GetQueueForWorker();
        return workers_exit_ || queue;
      });
      if (workers_exit_) {
        return;
      }
      job = queue->front();
      queue->pop_front();
      job.entry->made_ahead_queued = false;
      ++jobs_running_;
      library_jobs_running_ += uint32_t(job.library_ahead);
    }
    RunJob(job);
  }
}

std::deque<Pipelines::Job>* Pipelines::GetQueueForWorker() {
  // Outside of loading, the game needs the processor.
  const uint32_t threads =
      boost_ ? uint32_t(workers_.size()) : std::min(uint32_t(workers_.size()), kMaxWorkersInPlay);
  if (jobs_running_ >= threads) {
    return nullptr;
  }
  for (std::deque<Job>* queue : {&jobs_, &variant_jobs_, &warmup_jobs_}) {
    if (!queue->empty()) {
      return queue;
    }
  }
  const uint32_t library_threads = boost_ ? threads : std::max(threads / 2, uint32_t(1));
  return !library_jobs_.empty() && library_jobs_running_ < library_threads ? &library_jobs_
                                                                           : nullptr;
}

void Pipelines::SetBoost(bool boost) {
  {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    if (boost_ == boost) {
      return;
    }
    boost_ = boost;
  }
  jobs_cv_.notify_all();
}

void Pipelines::RunJob(const Job& job) {
  VkPipeline pipeline = CreatePipeline(job.key, job.render_pass_key);
  job.entry->pipeline.store(pipeline, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(done_mutex_);
    job.entry->done.store(true, std::memory_order_release);
  }
  done_cv_.notify_all();
  if (job.warmup) {
    warmup_end_.store(std::chrono::steady_clock::now(), std::memory_order_relaxed);
    warmup_left_.fetch_sub(1, std::memory_order_release);
  }
  if (job.library_ahead) {
    libraries_left_.fetch_sub(1, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    --jobs_running_;
    library_jobs_running_ -= uint32_t(job.library_ahead);
  }
  idle_cv_.notify_all();
}

bool Pipelines::ClaimQueuedJob(Entry* entry) {
  std::optional<Job> job;
  {
    std::lock_guard lock(jobs_mutex_);
    job = TakeQueuedPipelineJob(jobs_, entry);
    if (!job) job = TakeQueuedPipelineJob(warmup_jobs_, entry);
    if (!job) job = TakeQueuedPipelineJob(variant_jobs_, entry);
    if (!job) job = TakeQueuedPipelineJob(library_jobs_, entry);
    if (!job) return false;  // Already being compiled, or finished.
    entry->made_ahead_queued = false;
    ++jobs_running_;
    library_jobs_running_ += uint32_t(job->library_ahead);
  }
  RunJob(*job);
  // No worker finished it, one may be waiting for its place.
  jobs_cv_.notify_one();
  return true;
}

void Pipelines::AwaitIdle() {
  std::unique_lock<std::mutex> lock(jobs_mutex_);
  idle_cv_.wait(lock, [this]() {
    return workers_.empty() ||
           (jobs_.empty() && variant_jobs_.empty() && warmup_jobs_.empty() && !jobs_running_);
  });
}

bool Pipelines::IsIdle() {
  std::lock_guard<std::mutex> lock(jobs_mutex_);
  return jobs_.empty() && variant_jobs_.empty() && warmup_jobs_.empty() && !jobs_running_;
}

void Pipelines::PromoteMadeAhead(Entry* entry, bool variant) {
  {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    if (!entry->made_ahead_queued) {
      return;
    }
    entry->made_ahead_queued = false;
    std::optional<Job> job = TakeQueuedPipelineJob(warmup_jobs_, entry);
    if (!job) job = TakeQueuedPipelineJob(library_jobs_, entry);
    if (!job) {
      return;
    }
    if (variant) {
      variant_jobs_.push_back(*job);
    } else {
      jobs_.push_front(*job);
    }
  }
  // The threads may all be waiting for a library to be allowed.
  jobs_cv_.notify_one();
}

bool Pipelines::AwaitEntry(Entry* entry, uint32_t wait_ms) {
  auto done = [entry]() { return entry->done.load(std::memory_order_acquire); };
  if (done()) {
    return true;
  }
  const bool until_done = wait_ms == uint32_t(kPipelineWaitUntilCreated);
  if (until_done && ClaimQueuedJob(entry)) {
    return true;
  }
  PromoteMadeAhead(entry, false);
  std::unique_lock<std::mutex> lock(done_mutex_);
  if (until_done) {
    done_cv_.wait(lock, done);
    return true;
  }
  return wait_ms ? done_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), done) : done();
}

void Pipelines::DropWarmup() {
  std::deque<Job> dropped, dropped_libraries;
  {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    dropped.swap(warmup_jobs_);
    dropped_libraries.swap(library_jobs_);
  }
  // Not started, so no worker holds their entries, and only this thread looks
  // the maps up: forgotten, a draw that needs one later creates it again.
  warmup_left_.fetch_sub(uint32_t(dropped.size()), std::memory_order_relaxed);
  for (const Job& job : dropped) {
    pipelines_.erase(job.key);
  }
  libraries_left_.fetch_sub(uint32_t(dropped_libraries.size()), std::memory_order_relaxed);
  for (const Job& job : dropped_libraries) {
    libraries_.erase(job.key);
  }
  idle_cv_.notify_all();
}

bool Pipelines::GetPipelineCacheData(std::vector<uint8_t>& data_out, size_t max_size,
                                     size_t* cache_size_out, bool await_idle) {
  data_out.clear();
  if (cache_size_out) {
    *cache_size_out = 0;
  }
  if (!submitter_ || pipeline_cache_ == VK_NULL_HANDLE) {
    return false;
  }
  if (await_idle) {
    AwaitIdle();
  }
  // Retries VK_INCOMPLETE: without await_idle, workers may add pipelines
  // between the size query and the copy.
  return vulkan::GetPipelineCacheData(*submitter_->vulkan_device(), pipeline_cache_, max_size,
                                      data_out, cache_size_out);
}

bool Pipelines::ReplacePipelineCache(const std::vector<uint8_t>& data) {
  if (!submitter_) {
    return false;
  }
  // No worker may be creating with the old one.
  AwaitIdle();
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  // A foreign cache would be ignored by the driver at best: dropped here, with
  // the reason (a driver update shows up as a long warm-up otherwise).
  const char* mismatch =
      data.empty() ? nullptr : vulkan::PipelineCacheHeaderMismatch(data, *vulkan_device);
  if (mismatch) {
    REXGPU_INFO("Native renderer: the stored pipeline cache is {}, starting empty", mismatch);
  }
  bool use_data = !data.empty() && !mismatch;
  VkPipelineCacheCreateInfo cache_info = {};
  cache_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  cache_info.initialDataSize = use_data ? data.size() : 0;
  cache_info.pInitialData = use_data ? data.data() : nullptr;
  VkPipelineCache new_cache = VK_NULL_HANDLE;
  if (dfn.vkCreatePipelineCache(device, &cache_info, nullptr, &new_cache) != VK_SUCCESS) {
    // Not even an empty one: the old cache stays.
    if (!use_data) {
      return false;
    }
    use_data = false;
    // Data the header check let through but the driver refused: the cache it
    // would have warmed starts empty.
    REXGPU_WARN("Native renderer: the stored pipeline cache was not accepted, starting empty");
    cache_info.initialDataSize = 0;
    cache_info.pInitialData = nullptr;
    if (dfn.vkCreatePipelineCache(device, &cache_info, nullptr, &new_cache) != VK_SUCCESS) {
      return false;
    }
  }
  // Pipelines made with the old one don't refer to it.
  util::DestroyAndNullHandle(dfn.vkDestroyPipelineCache, device, pipeline_cache_);
  pipeline_cache_ = new_cache;
  return use_data;
}

void Pipelines::StopWorkers() {
  {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    workers_exit_ = true;
    // Not started: their entries stay without a pipeline.
    for (std::deque<Job>* queue : {&jobs_, &variant_jobs_, &warmup_jobs_, &library_jobs_}) {
      for (const Job& job : *queue) {
        warmup_left_.fetch_sub(uint32_t(job.warmup), std::memory_order_relaxed);
        libraries_left_.fetch_sub(uint32_t(job.library_ahead), std::memory_order_relaxed);
      }
      queue->clear();
    }
  }
  jobs_cv_.notify_all();
  for (std::thread& worker : workers_) {
    worker.join();
  }
  workers_.clear();
}

void Pipelines::Shutdown() {
  if (!submitter_) {
    return;
  }
  // Before anything they use is destroyed.
  StopWorkers();
  jobs_running_ = 0;
  library_jobs_running_ = 0;
  boost_ = false;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  if (vulkan_device) {
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    for (EntryMap* entries : {&pipelines_, &libraries_}) {
      for (auto& [key, entry] : *entries) {
        dfn.vkDestroyPipeline(device, entry->linked, nullptr);
        dfn.vkDestroyPipeline(device, entry->pipeline.load(std::memory_order_acquire), nullptr);
      }
    }
    util::DestroyAndNullHandle(dfn.vkDestroyPipelineCache, device, pipeline_cache_);
    for (VkShaderModule& shader_module : tessellation_vertex_shaders_) {
      util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device, shader_module);
    }
    for (auto& [key, shader_module] : tessellation_control_shaders_) {
      if (shader_module != VK_NULL_HANDLE) {
        dfn.vkDestroyShaderModule(device, shader_module, nullptr);
      }
    }
    for (auto& [hash, render_pass] : render_passes_) {
      dfn.vkDestroyRenderPass(device, render_pass.second, nullptr);
    }
    for (auto& [key, pipeline_layout] : pipeline_layouts_) {
      dfn.vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    }
    for (auto& [key, set_layout] : texture_set_layouts_) {
      dfn.vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    }
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, constants_set_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                               shared_memory_set_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, empty_set_layout_);
  }
  variant_pipelines_.clear();
  pipelines_.clear();
  libraries_.clear();
  linked_pipeline_count_ = 0;
  pipeline_request_count_ = 0;
  tessellation_vertex_shader_attempted_[0] = false;
  tessellation_vertex_shader_attempted_[1] = false;
  tessellation_control_shaders_.clear();
  render_passes_.clear();
  layouts_.clear();
  pipeline_layouts_.clear();
  texture_set_layouts_.clear();
  submitter_ = nullptr;
}

VkDescriptorSetLayout Pipelines::GetTextureSetLayout(bool vertex, uint32_t texture_count,
                                                     uint32_t sampler_count) {
  if (!texture_count && !sampler_count) {
    return empty_set_layout_;
  }
  uint64_t key = uint64_t(texture_count & 0xFFFF) | (uint64_t(sampler_count & 0xFFFF) << 16) |
                 (uint64_t(vertex) << 32);
  auto it = texture_set_layouts_.find(key);
  if (it != texture_set_layouts_.end()) {
    return it->second;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkShaderStageFlags stage = vertex ? guest_vertex_stages_ : VK_SHADER_STAGE_FRAGMENT_BIT;
  // Images first, then the samplers (the translator's binding order).
  std::vector<VkDescriptorSetLayoutBinding> bindings(texture_count + sampler_count);
  for (uint32_t i = 0; i < texture_count + sampler_count; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType =
        i < texture_count ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = stage;
    bindings[i].pImmutableSamplers = nullptr;
  }
  VkDescriptorSetLayoutCreateInfo layout_info = {};
  layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  if (!vertex && PixelTexturesPushed(texture_count, sampler_count)) {
    layout_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  }
  layout_info.bindingCount = uint32_t(bindings.size());
  layout_info.pBindings = bindings.data();
  VkDescriptorSetLayout set_layout;
  if (vulkan_device->functions().vkCreateDescriptorSetLayout(vulkan_device->device(), &layout_info,
                                                             nullptr, &set_layout) != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create a descriptor set layout for {} textures and "
                 "{} samplers",
                 texture_count, sampler_count);
    return VK_NULL_HANDLE;
  }
  texture_set_layouts_.emplace(key, set_layout);
  return set_layout;
}

VkPipelineLayout Pipelines::GetPipelineLayout(VkDescriptorSetLayout textures_vertex,
                                              VkDescriptorSetLayout textures_pixel) {
  const auto [it, inserted] =
      pipeline_layouts_.try_emplace({textures_vertex, textures_pixel}, VK_NULL_HANDLE);
  if (!inserted) {
    return it->second;
  }
  VkDescriptorSetLayout set_layouts[SpirvShaderTranslator::kDescriptorSetCount];
  set_layouts[SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram] =
      shared_memory_set_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetConstants] = constants_set_layout_;
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesVertex] = textures_vertex;
  set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesPixel] = textures_pixel;
  VkPipelineLayoutCreateInfo pipeline_layout_info = {};
  pipeline_layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  if (libraries_enabled_) {
    // In all of them: only layouts equal in this are compatible, with the
    // libraries' and for the descriptor sets bound across draws.
    pipeline_layout_info.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
  }
  pipeline_layout_info.setLayoutCount = SpirvShaderTranslator::kDescriptorSetCount;
  pipeline_layout_info.pSetLayouts = set_layouts;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  if (vulkan_device->functions().vkCreatePipelineLayout(
          vulkan_device->device(), &pipeline_layout_info, nullptr, &it->second) != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create a pipeline layout");
    pipeline_layouts_.erase(it);
    return VK_NULL_HANDLE;
  }
  return it->second;
}

const Pipelines::Layout* Pipelines::GetLayout(uint32_t vertex_textures, uint32_t vertex_samplers,
                                              uint32_t pixel_textures,
                                              uint32_t pixel_samplers) {
  uint64_t key = uint64_t(vertex_textures & 0xFFFF) | (uint64_t(vertex_samplers & 0xFFFF) << 16) |
                 (uint64_t(pixel_textures & 0xFFFF) << 32) |
                 (uint64_t(pixel_samplers & 0xFFFF) << 48);
  auto it = layouts_.find(key);
  if (it != layouts_.end()) {
    return it->second.get();
  }
  auto layout = std::make_unique<Layout>();
  layout->textures_vertex = GetTextureSetLayout(true, vertex_textures, vertex_samplers);
  layout->textures_pixel = GetTextureSetLayout(false, pixel_textures, pixel_samplers);
  layout->textures_pixel_pushed = PixelTexturesPushed(pixel_textures, pixel_samplers);
  if (layout->textures_vertex == VK_NULL_HANDLE || layout->textures_pixel == VK_NULL_HANDLE) {
    return nullptr;
  }
  layout->pipeline_layout = GetPipelineLayout(layout->textures_vertex, layout->textures_pixel);
  if (layout->pipeline_layout == VK_NULL_HANDLE) {
    return nullptr;
  }
  if (libraries_enabled_) {
    layout->vertex_library_layout = GetPipelineLayout(layout->textures_vertex, VK_NULL_HANDLE);
    layout->pixel_library_layout = GetPipelineLayout(VK_NULL_HANDLE, layout->textures_pixel);
    if (layout->vertex_library_layout == VK_NULL_HANDLE ||
        layout->pixel_library_layout == VK_NULL_HANDLE) {
      return nullptr;
    }
  }
  const Layout* result = layout.get();
  layouts_.emplace(key, std::move(layout));
  return result;
}

VkRenderPass Pipelines::GetRenderPass(const RenderPassKey& key) {
  uint64_t hash = HashRenderPassKey(key);
  auto range = render_passes_.equal_range(hash);
  for (auto it = range.first; it != range.second; ++it) {
    if (!std::memcmp(&it->second.first, &key, sizeof(key))) {
      return it->second.second;
    }
  }

  // Loaded and stored in the attachment layouts: layout changes are barriers
  // outside (RenderTargets::Transition). The dependencies order these
  // attachment accesses after and before those of the passes, clears and
  // copies around this one.
  VkAttachmentDescription attachments[xenos::kMaxColorRenderTargets + 1] = {};
  VkAttachmentReference color_references[xenos::kMaxColorRenderTargets];
  uint32_t attachment_count = 0;
  uint32_t color_reference_count = 0;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (key.color[i] == VK_FORMAT_UNDEFINED) {
      color_references[i].attachment = VK_ATTACHMENT_UNUSED;
      color_references[i].layout = VK_IMAGE_LAYOUT_UNDEFINED;
      continue;
    }
    VkAttachmentDescription& attachment = attachments[attachment_count];
    attachment.format = key.color[i];
    attachment.samples = key.samples;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_references[i].attachment = attachment_count++;
    color_references[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_reference_count = i + 1;
  }
  VkAttachmentReference depth_reference = {};
  bool depth = key.depth != VK_FORMAT_UNDEFINED;
  if (depth) {
    VkAttachmentDescription& attachment = attachments[attachment_count];
    attachment.format = key.depth;
    attachment.samples = key.samples;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_reference.attachment = attachment_count++;
    depth_reference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  }
  // No attachments: draws only exporting to memory (single-sampled).

  VkSubpassDescription subpass = {};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = color_reference_count;
  subpass.pColorAttachments = color_reference_count ? color_references : nullptr;
  subpass.pDepthStencilAttachment = depth ? &depth_reference : nullptr;

  constexpr VkPipelineStageFlags kAttachmentStages =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  constexpr VkAccessFlags kAttachmentWrites =
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  constexpr VkAccessFlags kAttachmentAccesses =
      kAttachmentWrites | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
  VkSubpassDependency dependencies[2] = {};
  dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  dependencies[0].dstSubpass = 0;
  dependencies[0].srcStageMask = kAttachmentStages | VK_PIPELINE_STAGE_TRANSFER_BIT;
  dependencies[0].dstStageMask = kAttachmentStages;
  dependencies[0].srcAccessMask = kAttachmentWrites | VK_ACCESS_TRANSFER_WRITE_BIT;
  dependencies[0].dstAccessMask = kAttachmentAccesses;
  dependencies[1].srcSubpass = 0;
  dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  dependencies[1].srcStageMask = kAttachmentStages;
  dependencies[1].dstStageMask = kAttachmentStages | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  dependencies[1].srcAccessMask = kAttachmentWrites;
  dependencies[1].dstAccessMask = kAttachmentAccesses | VK_ACCESS_TRANSFER_READ_BIT |
                                  VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

  VkRenderPassCreateInfo render_pass_info = {};
  render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  render_pass_info.attachmentCount = attachment_count;
  render_pass_info.pAttachments = attachments;
  render_pass_info.subpassCount = 1;
  render_pass_info.pSubpasses = &subpass;
  render_pass_info.dependencyCount = 2;
  render_pass_info.pDependencies = dependencies;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkRenderPass render_pass;
  if (vulkan_device->functions().vkCreateRenderPass(vulkan_device->device(), &render_pass_info,
                                                    nullptr, &render_pass) != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create a draw render pass");
    return VK_NULL_HANDLE;
  }
  render_passes_.emplace(hash, std::make_pair(key, render_pass));
  return render_pass;
}

Pipelines::PipelineKey Pipelines::GetLibraryKey(const PipelineKey& key, const Layout& layout,
                                                VkGraphicsPipelineLibraryFlagBitsEXT part) {
  PipelineKey library;
  std::memset(&library, 0, sizeof(library));
  library.library_part = uint8_t(part);
  switch (part) {
    case VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT:
      library.state.topology = key.state.topology;
      break;
    case VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT:
      library.vertex_shader = key.vertex_shader;
      library.render_pass = key.render_pass;
      library.pipeline_layout = layout.vertex_library_layout;
      library.state.polygon_mode = key.state.polygon_mode;
      library.state.depth_clamp = key.state.depth_clamp;
      break;
    case VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT:
      library.pixel_shader = key.pixel_shader;
      library.render_pass = key.render_pass;
      library.pipeline_layout = layout.pixel_library_layout;
      break;
    default:
      library.render_pass = key.render_pass;
      std::memcpy(library.state.color, key.state.color, sizeof(library.state.color));
      break;
  }
  return library;
}

Pipelines::Entry* Pipelines::RequestLibrary(const PipelineKey& library_key,
                                            const RenderPassKey& render_pass_key, bool ahead,
                                            uint32_t rank) {
  auto [it, inserted] = libraries_.try_emplace(library_key);
  if (inserted) {
    it->second = std::make_unique<Entry>();
    {
      std::lock_guard<std::mutex> lock(jobs_mutex_);
      it->second->made_ahead_queued = ahead;
      if (ahead) {
        libraries_left_.fetch_add(1, std::memory_order_relaxed);
        QueuePipelineJobByRank(
            library_jobs_, Job{library_key, render_pass_key, it->second.get(), false, true, rank});
      } else {
        jobs_.push_back(Job{library_key, render_pass_key, it->second.get()});
      }
    }
    jobs_cv_.notify_one();
  }
  return it->second.get();
}

VkPipeline Pipelines::GetSmallLibrary(const PipelineKey& library_key,
                                      const RenderPassKey& render_pass_key) {
  auto [it, inserted] = libraries_.try_emplace(library_key);
  if (inserted) {
    it->second = std::make_unique<Entry>();
    it->second->pipeline.store(CreatePipeline(library_key, render_pass_key),
                               std::memory_order_relaxed);
    it->second->done.store(true, std::memory_order_release);
  }
  return it->second->pipeline.load(std::memory_order_relaxed);
}

void Pipelines::PrepareLibraries(VkShaderModule vertex_shader, VkShaderModule pixel_shader,
                                 const RenderPassKey& render_pass_key, const Layout& layout,
                                 const PipelineState& state, uint32_t rank) {
  if (!libraries_enabled_ || workers_.empty()) {
    return;
  }
  PipelineKey key;
  std::memset(&key, 0, sizeof(key));
  key.render_pass = GetRenderPass(render_pass_key);
  if (key.render_pass == VK_NULL_HANDLE) {
    return;
  }
  key.vertex_shader = vertex_shader;
  key.pixel_shader = pixel_shader;
  key.state = state;
  if (vertex_shader != VK_NULL_HANDLE) {
    RequestLibrary(
        GetLibraryKey(key, layout, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT),
        render_pass_key, true, rank);
  }
  if (pixel_shader != VK_NULL_HANDLE) {
    RequestLibrary(GetLibraryKey(key, layout, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT),
                   render_pass_key, true, rank);
  }
}

bool Pipelines::CanLink(const PipelineKey& key, const Layout& layout, bool allow_async) const {
  if (!libraries_enabled_ || workers_.empty() || key.tessellation_vertex_shader != VK_NULL_HANDLE ||
      key.state.rasterizer_discard) {
    return false;
  }
  auto is_ready = [&](VkGraphicsPipelineLibraryFlagBitsEXT part) {
    const auto it = libraries_.find(GetLibraryKey(key, layout, part));
    return it != libraries_.end() && it->second->done.load(std::memory_order_acquire) &&
           it->second->pipeline.load(std::memory_order_relaxed) != VK_NULL_HANDLE;
  };
  if (key.pixel_shader != VK_NULL_HANDLE &&
      !is_ready(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)) {
    return false;
  }
  // Compiling a vertex shader alone, here, gains nothing without a pixel
  // shader's done.
  return (allow_async && key.pixel_shader != VK_NULL_HANDLE) ||
         is_ready(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
}

VkPipeline Pipelines::LinkPipeline(const PipelineKey& key, const RenderPassKey& render_pass_key,
                                   const Layout& layout, uint32_t wait_ms, bool& pending_out) {
  auto library_key = [&](VkGraphicsPipelineLibraryFlagBitsEXT part) {
    return GetLibraryKey(key, layout, part);
  };
  Entry* vertex_shader =
      RequestLibrary(library_key(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT),
                     render_pass_key, false);
  if (!AwaitEntry(vertex_shader, wait_ms)) {
    pending_out = true;
    return VK_NULL_HANDLE;
  }
  const VkPipeline libraries[] = {
      GetSmallLibrary(library_key(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT),
                      render_pass_key),
      vertex_shader->pipeline.load(std::memory_order_relaxed),
      // Without a shader small too, with one there already (CanLink).
      GetSmallLibrary(library_key(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT),
                      render_pass_key),
      GetSmallLibrary(library_key(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT),
                      render_pass_key),
  };
  if (std::find(std::begin(libraries), std::end(libraries), VkPipeline(VK_NULL_HANDLE)) !=
      std::end(libraries)) {
    return VK_NULL_HANDLE;
  }
  VkPipelineLibraryCreateInfoKHR library_info = {};
  library_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  library_info.libraryCount = uint32_t(std::size(libraries));
  library_info.pLibraries = libraries;
  VkGraphicsPipelineCreateInfo pipeline_info = {};
  pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_info.pNext = &library_info;
  pipeline_info.layout = key.pipeline_layout;
  pipeline_info.renderPass = key.render_pass;
  pipeline_info.basePipelineIndex = -1;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkPipeline pipeline = VK_NULL_HANDLE;
  const VkResult result = vulkan_device->functions().vkCreateGraphicsPipelines(
      vulkan_device->device(), VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline);
  if (result != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to link a graphics pipeline ({})", int32_t(result));
    return VK_NULL_HANDLE;
  }
  ++linked_pipeline_count_;
  return pipeline;
}

VkPipeline Pipelines::GetPipeline(VkShaderModule vertex_shader, VkShaderModule pixel_shader,
                                  VkShaderModule tessellation_vertex_shader,
                                  VkShaderModule tessellation_control_shader,
                                  const RenderPassKey& render_pass_key, const Layout& layout,
                                  const PipelineState& state, bool allow_async, uint32_t wait_ms,
                                  bool& pending_out, bool* requested_first_out,
                                  uint32_t* variant_budget, bool warmup) {
  pending_out = false;
  if (requested_first_out) {
    *requested_first_out = false;
  }
  VkRenderPass render_pass = GetRenderPass(render_pass_key);
  if (render_pass == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  PipelineKey key;
  std::memset(&key, 0, sizeof(key));
  key.vertex_shader = vertex_shader;
  key.pixel_shader = pixel_shader;
  key.tessellation_vertex_shader = tessellation_vertex_shader;
  key.tessellation_control_shader = tessellation_control_shader;
  key.render_pass = render_pass;
  key.pipeline_layout = layout.pipeline_layout;
  key.state = GetStaticPipelineState(state, caps_);
  if (pixel_shader == VK_NULL_HANDLE) {
    // Nothing to write.
    for (PipelineState::ColorTarget& target : key.state.color) {
      target.write_mask = 0;
    }
  }
  // For a draw, now.
  const bool for_draw = !warmup && !variant_budget;
  bool link = false;
  Entry* entry;
  auto it = pipelines_.find(key);
  if (it != pipelines_.end()) {
    entry = it->second.get();
  } else {
    if (variant_budget) {
      if (!*variant_budget || workers_.empty()) {
        return VK_NULL_HANDLE;
      }
      --*variant_budget;
    }
    // A failure is kept too: not tried again for every draw.
    if (requested_first_out) {
      *requested_first_out = true;
    }
    auto new_entry = std::make_unique<Entry>();
    new_entry->variant_budget = variant_budget;
    entry = new_entry.get();
    auto inserted = pipelines_.emplace(key, std::move(new_entry)).first;
    if (variant_budget) {
      variant_pipelines_[pixel_shader].push_back(&inserted->first);
    }
    ++pipeline_request_count_;
    link = for_draw && CanLink(key, layout, allow_async);
    if ((allow_async || variant_budget || link) && !workers_.empty()) {
      {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        if (warmup) {
          entry->made_ahead_queued = true;
          warmup_left_.fetch_add(1, std::memory_order_relaxed);
          warmup_jobs_.push_back(Job{key, render_pass_key, entry, true});
        } else {
          auto& queue = variant_budget || link ? variant_jobs_ : jobs_;
          queue.push_back(Job{key, render_pass_key, entry});
        }
      }
      jobs_cv_.notify_one();
    } else {
      entry->pipeline.store(CreatePipeline(key, render_pass_key), std::memory_order_relaxed);
      entry->done.store(true, std::memory_order_release);
    }
  }
  if (!entry->done.load(std::memory_order_acquire)) {
    if (for_draw && !entry->link_failed) {
      if (entry->linked != VK_NULL_HANDLE) {
        return entry->linked;
      }
      // Also one asked for before, its shaders compiled since.
      if (link || CanLink(key, layout, allow_async)) {
        entry->linked = LinkPipeline(key, render_pass_key, layout, wait_ms, pending_out);
        if (entry->linked != VK_NULL_HANDLE || pending_out) {
          return entry->linked;
        }
        entry->link_failed = true;
      }
    }
    if (!variant_budget && (!allow_async || wait_ms == uint32_t(kPipelineWaitUntilCreated)) &&
        ClaimQueuedJob(entry)) {
      return entry->pipeline.load(std::memory_order_relaxed);
    }
    if (!warmup) {
      PromoteMadeAhead(entry, variant_budget != nullptr);
    }
    if (variant_budget) {
      pending_out = true;
      return VK_NULL_HANDLE;
    }
    std::unique_lock<std::mutex> lock(done_mutex_);
    auto done = [entry]() { return entry->done.load(std::memory_order_acquire); };
    if (!allow_async) {
      // Needed now (being created in the background since an earlier draw).
      done_cv_.wait(lock, done);
    } else if (!wait_ms || !done_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), done)) {
      pending_out = true;
      return VK_NULL_HANDLE;
    }
  }
  const VkPipeline pipeline = entry->pipeline.load(std::memory_order_relaxed);
  return pipeline != VK_NULL_HANDLE ? pipeline : entry->linked;
}

bool Pipelines::RetireTextureVariant(VkShaderModule module, uint32_t& retired_pipelines) {
  if (module == VK_NULL_HANDLE) {
    return true;
  }
  auto variant = variant_pipelines_.find(module);
  if (variant == variant_pipelines_.end()) {
    return true;
  }
  // A queued or running creation still holds the module and Entry pointer.
  // Acquire the worker's done flag before reading or destroying its pipeline.
  for (const PipelineKey* key : variant->second) {
    if (!pipelines_.find(*key)->second->done.load(std::memory_order_acquire)) {
      return false;
    }
  }
  const auto* device = submitter_->vulkan_device();
  for (const PipelineKey* key : variant->second) {
    auto it = pipelines_.find(*key);
    Entry& entry = *it->second;
    VkPipeline pipeline = entry.pipeline.load(std::memory_order_relaxed);
    if (pipeline != VK_NULL_HANDLE) {
      device->functions().vkDestroyPipeline(device->device(), pipeline, nullptr);
    }
    ++*entry.variant_budget;
    ++retired_pipelines;
    pipelines_.erase(it);
  }
  variant_pipelines_.erase(variant);
  return true;
}

VkShaderModule Pipelines::GetTessellationVertexShader(bool adaptive) {
  uint32_t index = adaptive ? 1 : 0;
  if (!tessellation_supported_ || tessellation_vertex_shader_attempted_[index]) {
    return tessellation_vertex_shaders_[index];
  }
  tessellation_vertex_shader_attempted_[index] = true;
  std::string source = adaptive ? vulkan::GetTessellationAdaptiveVertexShaderGlsl()
                                : vulkan::GetTessellationIndexedVertexShaderGlsl();
  std::vector<uint32_t> spirv;
  std::string error;
  if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_VERTEX_BIT, source, spirv, error)) {
    REXGPU_ERROR("Native renderer: failed to compile the {} tessellation vertex shader: {}",
                 adaptive ? "adaptive" : "indexed", error);
    return VK_NULL_HANDLE;
  }
  tessellation_vertex_shaders_[index] = util::CreateShaderModule(
      submitter_->vulkan_device(), spirv.data(), sizeof(uint32_t) * spirv.size());
  return tessellation_vertex_shaders_[index];
}

VkShaderModule Pipelines::GetTessellationControlShader(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  if (!tessellation_supported_) {
    return VK_NULL_HANDLE;
  }
  uint32_t key = (uint32_t(host_vertex_shader_type) << 2) | uint32_t(tessellation_mode);
  auto it = tessellation_control_shaders_.find(key);
  if (it != tessellation_control_shaders_.end()) {
    return it->second;
  }
  // A failure is kept too.
  VkShaderModule& shader_module = tessellation_control_shaders_[key];
  shader_module = VK_NULL_HANDLE;
  uint32_t input_control_points =
      vulkan::TessellationInputControlPoints(host_vertex_shader_type, tessellation_mode);
  uint32_t output_control_points =
      vulkan::TessellationOutputControlPoints(host_vertex_shader_type, tessellation_mode);
  if (!input_control_points || !output_control_points) {
    return VK_NULL_HANDLE;
  }
  std::string source = vulkan::GetTessellationControlShaderGlsl(
      host_vertex_shader_type, tessellation_mode, input_control_points, output_control_points);
  std::vector<uint32_t> spirv;
  std::string error;
  if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, source, spirv,
                                  error)) {
    REXGPU_ERROR("Native renderer: failed to compile a tessellation control shader ({:X}): {}",
                 key, error);
    return VK_NULL_HANDLE;
  }
  shader_module = util::CreateShaderModule(submitter_->vulkan_device(), spirv.data(),
                                           sizeof(uint32_t) * spirv.size());
  return shader_module;
}

VkPipeline Pipelines::CreatePipeline(const PipelineKey& key,
                                     const RenderPassKey& render_pass_key) const {
  const PipelineState& state = key.state;

  VkPipelineShaderStageCreateInfo stages[4] = {};
  uint32_t stage_count = 0;
  auto add_stage = [&](VkShaderStageFlagBits stage, VkShaderModule shader_module) {
    stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_count].stage = stage;
    stages[stage_count].module = shader_module;
    stages[stage_count].pName = "main";
    ++stage_count;
  };
  // Tessellated: the host's vertex and control shaders, then the guest's
  // vertex shader as the evaluation shader.
  const bool tessellated = key.tessellation_vertex_shader != VK_NULL_HANDLE;
  if (tessellated) {
    add_stage(VK_SHADER_STAGE_VERTEX_BIT, key.tessellation_vertex_shader);
    add_stage(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, key.tessellation_control_shader);
    add_stage(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, key.vertex_shader);
  } else if (key.vertex_shader != VK_NULL_HANDLE) {
    add_stage(VK_SHADER_STAGE_VERTEX_BIT, key.vertex_shader);
  }
  // Depth-only draws have no fragment shader: the write masks are 0.
  if (key.pixel_shader != VK_NULL_HANDLE) {
    add_stage(VK_SHADER_STAGE_FRAGMENT_BIT, key.pixel_shader);
  }

  // Vertices are fetched by the shaders from the shared memory.
  VkPipelineVertexInputStateCreateInfo vertex_input = {};
  vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly = {};
  input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly.topology = VkPrimitiveTopology(state.topology);
  input_assembly.primitiveRestartEnable = state.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineTessellationStateCreateInfo tessellation = {};
  tessellation.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
  tessellation.patchControlPoints = state.patch_control_points;

  VkPipelineViewportStateCreateInfo viewport = {};
  viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport.viewportCount = 1;
  viewport.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo rasterization = {};
  rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization.depthClampEnable = state.depth_clamp ? VK_TRUE : VK_FALSE;
  rasterization.rasterizerDiscardEnable = state.rasterizer_discard ? VK_TRUE : VK_FALSE;
  rasterization.polygonMode = VkPolygonMode(state.polygon_mode);
  rasterization.cullMode = VkCullModeFlags(state.cull_mode);
  rasterization.frontFace = VkFrontFace(state.front_face);
  rasterization.depthBiasEnable = state.depth_bias ? VK_TRUE : VK_FALSE;
  rasterization.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo multisample = {};
  multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  multisample.rasterizationSamples = render_pass_key.samples;

  VkPipelineDepthStencilStateCreateInfo depth_stencil = {};
  depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil.depthTestEnable = state.depth_test ? VK_TRUE : VK_FALSE;
  depth_stencil.depthWriteEnable = state.depth_write ? VK_TRUE : VK_FALSE;
  depth_stencil.depthCompareOp = VkCompareOp(state.depth_compare);
  depth_stencil.stencilTestEnable = state.stencil_test ? VK_TRUE : VK_FALSE;
  depth_stencil.front.failOp = VkStencilOp(state.stencil_front[0]);
  depth_stencil.front.passOp = VkStencilOp(state.stencil_front[1]);
  depth_stencil.front.depthFailOp = VkStencilOp(state.stencil_front[2]);
  depth_stencil.front.compareOp = VkCompareOp(state.stencil_front[3]);
  depth_stencil.back.failOp = VkStencilOp(state.stencil_back[0]);
  depth_stencil.back.passOp = VkStencilOp(state.stencil_back[1]);
  depth_stencil.back.depthFailOp = VkStencilOp(state.stencil_back[2]);
  depth_stencil.back.compareOp = VkCompareOp(state.stencil_back[3]);

  // One blend state per colour attachment slot of the subpass, holes
  // included.
  VkPipelineColorBlendAttachmentState blend_attachments[xenos::kMaxColorRenderTargets] = {};
  uint32_t blend_attachment_count = 0;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (render_pass_key.color[i] == VK_FORMAT_UNDEFINED) {
      continue;
    }
    const PipelineState::ColorTarget& target = state.color[i];
    VkPipelineColorBlendAttachmentState& blend = blend_attachments[i];
    blend.blendEnable = target.blend ? VK_TRUE : VK_FALSE;
    blend.srcColorBlendFactor = VkBlendFactor(target.src_color);
    blend.dstColorBlendFactor = VkBlendFactor(target.dst_color);
    blend.colorBlendOp = VkBlendOp(target.color_op);
    blend.srcAlphaBlendFactor = VkBlendFactor(target.src_alpha);
    blend.dstAlphaBlendFactor = VkBlendFactor(target.dst_alpha);
    blend.alphaBlendOp = VkBlendOp(target.alpha_op);
    blend.colorWriteMask = target.write_mask;
    blend_attachment_count = i + 1;
  }
  VkPipelineColorBlendStateCreateInfo color_blend = {};
  color_blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  color_blend.attachmentCount = blend_attachment_count;
  color_blend.pAttachments = blend_attachment_count ? blend_attachments : nullptr;

  // All of it dynamic, even where a pipeline doesn't use it: binding a
  // pipeline without a state dynamic would invalidate what was set.
  static const VkDynamicState kDynamicStates[] = {
      // With caps_.extended_dynamic_state.
      VK_DYNAMIC_STATE_CULL_MODE,
      VK_DYNAMIC_STATE_FRONT_FACE,
      VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
      VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
      VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
      VK_DYNAMIC_STATE_STENCIL_OP,
      // Always.
      VK_DYNAMIC_STATE_VIEWPORT,
      VK_DYNAMIC_STATE_SCISSOR,
      VK_DYNAMIC_STATE_DEPTH_BIAS,
      VK_DYNAMIC_STATE_BLEND_CONSTANTS,
      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
      VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
      VK_DYNAMIC_STATE_STENCIL_REFERENCE,
  };
  VkPipelineDynamicStateCreateInfo dynamic = {};
  dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  constexpr uint32_t kExtendedDynamicStateCount = 10;
  const uint32_t first_dynamic_state =
      caps_.extended_dynamic_state ? 0 : kExtendedDynamicStateCount;
  dynamic.dynamicStateCount = uint32_t(std::size(kDynamicStates)) - first_dynamic_state;
  dynamic.pDynamicStates = kDynamicStates + first_dynamic_state;

  VkGraphicsPipelineCreateInfo pipeline_info = {};
  pipeline_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_info.stageCount = stage_count;
  pipeline_info.pStages = stages;
  pipeline_info.pVertexInputState = &vertex_input;
  pipeline_info.pInputAssemblyState = &input_assembly;
  pipeline_info.pTessellationState = tessellated ? &tessellation : nullptr;
  pipeline_info.pViewportState = &viewport;
  pipeline_info.pRasterizationState = &rasterization;
  pipeline_info.pMultisampleState = &multisample;
  pipeline_info.pDepthStencilState = &depth_stencil;
  pipeline_info.pColorBlendState = &color_blend;
  pipeline_info.pDynamicState = &dynamic;
  pipeline_info.layout = key.pipeline_layout;
  pipeline_info.renderPass = key.render_pass;
  pipeline_info.subpass = 0;
  pipeline_info.basePipelineIndex = -1;

  // A library: what the other parts are made of is ignored. Not in the
  // pipeline cache, which would hold every shader once more; the driver keeps
  // its own.
  VkGraphicsPipelineLibraryCreateInfoEXT library_info = {};
  library_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  library_info.flags = key.library_part;
  if (key.library_part) {
    pipeline_info.pNext = &library_info;
    pipeline_info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  }

  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkResult result = vulkan_device->functions().vkCreateGraphicsPipelines(
      vulkan_device->device(), key.library_part ? VK_NULL_HANDLE : pipeline_cache_, 1,
      &pipeline_info, nullptr, &pipeline);
  if (result != VK_SUCCESS) {
    REXGPU_ERROR("Native renderer: failed to create a graphics pipeline ({}, topology {}, part {})",
                 int32_t(result), uint32_t(state.topology), uint32_t(key.library_part));
    return VK_NULL_HANDLE;
  }
  return pipeline;
}

}  // namespace rex::graphics::native
