/**
 * @file        graphics/native/pipeline_storage.cpp
 * @brief       Native renderer: pipelines kept on disk and created again at start
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              After VulkanPipelineCache's shader storage (Xenia, Copyright 2022 Ben Vanik,
 *              BSD license), on the SDK's ShaderStorageWriter.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/native/pipeline_storage.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/native/composite.h>
#include <rex/graphics/native/edram_transfer.h>
#include <rex/graphics/native/pipeline_storage_policy.h>
#include <rex/graphics/native/resolve_pass.h>
#include <rex/graphics/native/shaders.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/hash.h>
#include <rex/logging.h>

namespace rex::graphics::native {

REXCVAR_DEFINE_INT32(native_pipeline_cache_save_max_mib, 64, "GPU",
                     "Largest Vulkan driver cache to snapshot during gameplay, in MiB. "
                     "Zero saves the driver cache only when closing the title.")
    .range(0, 2047)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(native_pipeline_cache_max_mib, 256, "GPU",
                     "Size of the Vulkan driver cache file, in MiB, above which the next start "
                     "begins with an empty one and compiles the stored pipelines again, as the "
                     "driver's cache never drops what is no longer used. Zero: no limit.")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace {
// 'NVKP', after the SDK's Vulkan backend's API magic.
constexpr uint32_t kPipelineStorageAPIMagicNative = 0x504B564E;
// The shortest time between two saves of the driver's cache during play.
constexpr auto kCacheSaveInterval = std::chrono::seconds(30);
// For analyzing created shaders at the end of a frame, and of a frame of a
// loading screen that waits for them.
constexpr auto kPrepareTime = std::chrono::milliseconds(1);
constexpr auto kPrepareTimeBoosted = std::chrono::milliseconds(8);
}  // namespace

PipelineStorage::~PipelineStorage() {
  Shutdown();
}

void PipelineStorage::Initialize(Shaders& shaders, Pipelines& pipelines) {
  shaders_ = &shaders;
  pipelines_ = &pipelines;
}

void PipelineStorage::Shutdown() {
  // Drain and close the description files before the potentially large driver cache save.
  writer_.ShutdownShaderStorage();
  FlushDriverCache();
  pipeline_cache_path_.clear();
  pass_pipelines_path_.clear();
  stored_passes_.clear();
  awaiting_.clear();
  awaited_shaders_.clear();
  awaited_recipes_.clear();
  prepared_.clear();
  prepared_shader_count_ = 0;
  prepared_pipeline_count_ = 0;
  pixel_variants_.Clear();
  created_.clear();
  created_hashes_.clear();
  likely_variants_.clear();
  stored_pixel_shaders_.clear();
  likely_variant_count_ = 0;
  UpdatePreparingCount();
}

size_t PipelineStorage::PassPipelineCount() const {
  return (passes_.transfers ? passes_.transfers->pipeline_count() : 0) +
         (passes_.resolve ? passes_.resolve->pipeline_count() : 0) +
         (passes_.composites ? passes_.composites->pipeline_count() : 0);
}

void PipelineStorage::SetPassPipelineCache(VkPipelineCache pipeline_cache) {
  if (passes_.transfers) {
    passes_.transfers->SetPipelineCache(pipeline_cache);
  }
  if (passes_.resolve) {
    passes_.resolve->SetPipelineCache(pipeline_cache);
  }
  if (passes_.composites) {
    passes_.composites->SetPipelineCache(pipeline_cache);
  }
}

std::vector<uint8_t> PipelineStorage::TakePassPipelinesToSave() {
  if (pass_pipelines_path_.empty()) {
    return {};
  }
  std::vector<PassPipelineKey> keys;
  if (passes_.transfers) {
    passes_.transfers->AppendPipelineKeys(keys);
  }
  if (passes_.resolve) {
    passes_.resolve->AppendPipelineKeys(keys);
  }
  if (passes_.composites) {
    passes_.composites->AppendPipelineKeys(keys);
  }
  keys = MergePassPipelines(std::move(keys), stored_passes_);
  if (keys == stored_passes_) {
    return {};
  }
  stored_passes_ = std::move(keys);
  return SerializePassPipelines(stored_passes_);
}

void PipelineStorage::ReadPassPipelines() {
  // An empty or a missing file, and one of another version, are the same.
  if (auto keys = ParsePassPipelines(vulkan::ReadPipelineCacheFile(pass_pipelines_path_))) {
    stored_passes_ = MergePassPipelines({}, *keys);
  }
}

void PipelineStorage::MakePassPipelines(uint32_t scale4) {
  if (stored_passes_.empty()) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  SetPassPipelineCache(pipelines_->pipeline_cache());
  size_t made = 0;
  for (const PassPipelineKey& key : stored_passes_) {
    switch (key.kind) {
      case PassPipelineKind::kEdramTransfer:
        made += passes_.transfers && passes_.transfers->MakePipeline(key.key, scale4);
        break;
      case PassPipelineKind::kResolve:
        made += passes_.resolve && passes_.resolve->MakePipeline(key.key);
        break;
      case PassPipelineKind::kComposite:
        made += passes_.composites && passes_.composites->MakePipeline(key.key);
        break;
    }
    progress_ahead_.fetch_sub(1, std::memory_order_release);
  }
  // Not for the ones made in the middle of a frame, on this thread: they could
  // wait for a snapshot of the cache being taken. The next start adds them.
  SetPassPipelineCache(VK_NULL_HANDLE);
  REXGPU_INFO("Native renderer: {} of {} stored pipelines of its own passes created in {} ms",
              made, stored_passes_.size(),
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count());
}

void PipelineStorage::FinishSave() {
  if (!saver_.valid()) {
    return;
  }
  const SaveResult result = saver_.get();
  if (result.saved) {
    saved_pipeline_count_ = saving_pipeline_count_;
    saved_cache_stamp_ = result.stamp;
    return;
  }
  const size_t max_mib = size_t(REXCVAR_GET(native_pipeline_cache_save_max_mib));
  if (max_mib && result.cache_size > max_mib * 1024 * 1024 && !logged_large_cache_) {
    logged_large_cache_ = true;
    REXGPU_INFO(
        "Native renderer: driver's pipeline cache is {} bytes (limit {} MiB), deferring its "
        "snapshot until title shutdown",
        result.cache_size, max_mib);
  }
}

PipelineStorage::SaveResult PipelineStorage::SaveDriverCache(
    Pipelines& pipelines, const std::filesystem::path& path, size_t max_size,
    const vulkan::PipelineCacheFileStamp& last, uint64_t base_size) {
  SaveResult result;
  std::vector<uint8_t> data;
  const auto snapshot_start = std::chrono::steady_clock::now();
  if (!pipelines.GetPipelineCacheData(data, max_size, &result.cache_size, false) ||
      data.empty()) {
    return result;
  }
  const auto snapshot_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - snapshot_start)
                               .count();
  const vulkan::PipelineCacheFileStamp stamp = vulkan::PipelineCacheFileStamp::Of(data);
  if (stamp.Matches(last)) {
    // Pipelines the cache already held (the warm-up, or ones made again).
    REXGPU_INFO(
        "Native renderer: the driver's pipeline cache is unchanged ({} bytes, snapshot {} ms), "
        "not written again",
        data.size(), snapshot_ms);
    result.saved = true;
    result.stamp = stamp;
    return result;
  }
  const vulkan::PipelineCacheFileTag tag = {SpirvShaderTranslator::Modification::kCodeVersion,
                                            base_size ? base_size : data.size()};
  if (!vulkan::WriteTaggedPipelineCacheFile(path, data, tag)) {
    REXGPU_WARN("Native renderer: can't write the driver's pipeline cache to {}",
                rex::path_to_utf8(path));
    return result;
  }
  REXGPU_INFO("Native renderer: saved {} bytes of the driver's pipeline cache (snapshot {} ms)",
              data.size(), snapshot_ms);
  result.saved = true;
  result.stamp = stamp;
  return result;
}

void PipelineStorage::FlushDriverCache() {
  FinishSave();
  if (!pipelines_ || pipeline_cache_path_.empty()) {
    return;
  }
  if (const std::vector<uint8_t> passes = TakePassPipelinesToSave(); !passes.empty()) {
    vulkan::WritePipelineCacheFile(pass_pipelines_path_, passes);
  }
  // What is created so far, without waiting for the rest: with a cold driver
  // cache the warm-up can outlast the session, and the exit waits briefly, so
  // waiting would save nothing and the next start would compile it all again.
  const uint64_t pipeline_count = RequestCount();
  if (pipeline_count == saved_pipeline_count_) {
    return;
  }
  const bool idle = pipelines_->IsIdle();
  const SaveResult result =
      SaveDriverCache(*pipelines_, pipeline_cache_path_, std::numeric_limits<size_t>::max(),
                      saved_cache_stamp_, driver_cache_base_size_);
  if (result.saved) {
    saved_cache_stamp_ = result.stamp;
    if (idle) {
      saved_pipeline_count_ = pipeline_count;
    }
  }
}

void PipelineStorage::OnFrameEnd() {
  if (!pipelines_ || pipeline_cache_path_.empty()) {
    return;
  }
  QueuePreparedPipelines();
  PrepareVariants();
  PrepareStoredPixelShaders();
  UpdatePreparingCount();
  auto now = std::chrono::steady_clock::now();
  if (warmup_count_ && !pipelines_->warmup_left()) {
    // Until here a cold driver cache costs the frames processor time, and the
    // variants made for them wait.
    REXGPU_INFO("Native renderer: the {} stored pipelines created in {:.1f} s", warmup_count_,
                std::chrono::duration<double>(
                    std::max(pipelines_->warmup_end(), warmup_start_) - warmup_start_)
                    .count());
    warmup_count_ = 0;
  }
  if (now - last_description_flush_ >= kCacheSaveInterval) {
    last_description_flush_ = now;
    if (const uint32_t linked = pipelines_->linked_pipeline_count();
        linked != logged_linked_count_) {
      REXGPU_INFO("Native renderer: {} new pipelines linked from compiled shaders so far", linked);
      logged_linked_count_ = linked;
    }
    writer_.RequestFlush(true, true);
  }
  if (now - last_save_ < kCacheSaveInterval) {
    return;
  }
  if (saver_.valid()) {
    if (saver_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      return;
    }
    FinishSave();
  }
  const uint64_t pipeline_count = RequestCount();
  const size_t max_mib = size_t(REXCVAR_GET(native_pipeline_cache_save_max_mib));
  if (!max_mib || pipeline_count == saved_pipeline_count_ || !pipelines_->IsIdle()) {
    return;
  }
  last_save_ = now;
  saving_pipeline_count_ = pipeline_count;
  // The snapshot too, off this thread: copying tens of MiB out of the driver
  // takes frame time (COGBox measured 110-335 ms frames for hundreds of MiB).
  // The cache is replaced or destroyed only after FinishSave.
  saver_ = std::async(std::launch::async, [pipelines = pipelines_, path = pipeline_cache_path_,
                                           passes_path = pass_pipelines_path_,
                                           passes = TakePassPipelinesToSave(),
                                           max_size = max_mib * 1024 * 1024,
                                           last = saved_cache_stamp_,
                                           base_size = driver_cache_base_size_]() {
    if (!passes.empty()) {
      vulkan::WritePipelineCacheFile(passes_path, passes);
    }
    return SaveDriverCache(*pipelines, path, max_size, last, base_size);
  });
}

std::vector<uint8_t> PipelineStorage::ReadDriverCache() {
  vulkan::PipelineCacheFileTag tag;
  std::vector<uint8_t> data = vulkan::ReadTaggedPipelineCacheFile(pipeline_cache_path_, tag);
  if (data.empty()) {
    return data;
  }
  if (tag.code_version != SpirvShaderTranslator::Modification::kCodeVersion) {
    REXGPU_INFO(
        "Native renderer: the driver's cache is of shaders generated by another version, "
        "starting empty; the stored pipelines are compiled again");
    return {};
  }
  const uint64_t max_mib = uint64_t(REXCVAR_GET(native_pipeline_cache_max_mib));
  if (vulkan::IsPipelineCacheOversized(data.size(), tag.base_size, max_mib * 1024 * 1024)) {
    REXGPU_INFO(
        "Native renderer: the driver's cache has grown to {} bytes (limit {} MiB), starting "
        "empty; the stored pipelines are compiled again",
        data.size(), max_mib);
    return {};
  }
  driver_cache_base_size_ = tag.base_size;
  return data;
}

void PipelineStorage::Load(const std::filesystem::path& cache_root, uint32_t title_id,
                           const Device& device, bool blocking) {
  if (!shaders_ || !pipelines_) {
    return;
  }
  Shutdown();
  progress_total_.store(0, std::memory_order_relaxed);
  progress_ahead_.store(0, std::memory_order_relaxed);

  ShaderStorageWriter<NativePipelineStoredDescription>::PipelineStorageConfig config;
  config.file_suffix = ".native.vk.xpso";
  config.api_magic = kPipelineStorageAPIMagicNative;
  config.version = CombinePipelineStorageVersions(NativePipelineDescription::kVersion,
                                                  SpirvShaderTranslator::Modification::kVersion);
  for (uint32_t version : SpirvShaderTranslator::Modification::kSameLayoutVersions) {
    config.compatible_versions.push_back(
        CombinePipelineStorageVersions(NativePipelineDescription::kVersion, version));
  }
  // Shaders loaded from this storage aren't written to it again.
  const uint32_t storage_index = writer_.storage_index() + 1;
  std::vector<NativePipelineStoredDescription> stored;
  if (!writer_.InitializeShaderStorage(
          cache_root, title_id, config,
          [&](xenos::ShaderType type, const uint32_t* ucode_dwords, uint32_t ucode_dword_count,
              uint64_t ucode_data_hash) {
            (void)ucode_data_hash;
            if (vulkan::VulkanShader* shader = shaders_->Load(type, ucode_dwords,
                                                              ucode_dword_count)) {
              shader->set_ucode_storage_index(storage_index);
            }
            return true;
          },
          // Translated below, for the pipelines that need them.
          nullptr, stored)) {
    return;
  }

  // The driver's cache of what it compiled, before anything is created with
  // it.
  std::filesystem::path local_root = GetShaderStorageLocalRoot(cache_root);
  std::error_code error_code;
  std::filesystem::create_directories(local_root, error_code);
  pipeline_cache_path_ =
      local_root / DriverCacheFileName(title_id, device.vendor_id, device.device_id);
  pass_pipelines_path_ =
      local_root / PassPipelinesFileName(title_id, device.vendor_id, device.device_id);
  // The one of all GPUs before: of older generated code whatever its GPU.
  std::filesystem::remove(local_root / OldDriverCacheFileName(title_id), error_code);
  driver_cache_base_size_ = 0;
  std::vector<uint8_t> cache_data;
  if (writer_.pipeline_storage_invalidated()) {
    // A VkPipelineCache never forgets: kept, it would carry the old version's
    // pipelines forever.
    if (std::filesystem::remove(pipeline_cache_path_, error_code)) {
      REXGPU_INFO(
          "Native renderer: stored pipelines of another version dropped, the driver's cache "
          "with them");
    }
  } else {
    cache_data = ReadDriverCache();
  }
  saved_cache_stamp_ = cache_data.empty() ? vulkan::PipelineCacheFileStamp{}
                                          : vulkan::PipelineCacheFileStamp::Of(cache_data);
  if (!pipelines_->ReplacePipelineCache(cache_data)) {
    // Empty: another driver version, or nothing to start from.
    driver_cache_base_size_ = 0;
  }
  last_save_ = std::chrono::steady_clock::now();
  last_description_flush_ = last_save_;
  saved_pipeline_count_ = 0;
  logged_large_cache_ = false;

  // The storage can have been generated on another GPU. Reject unsupported
  // vertex variants before they reach translation or pipeline creation.
  const size_t unsupported = std::erase_if(stored, [&](const auto& entry) {
    return !shaders_->translator().SupportsVertexDistances(
        SpirvShaderTranslator::Modification(entry.description.vertex_shader_modification));
  });
  if (unsupported) {
    REXGPU_INFO("Native renderer: {} stored pipelines need unsupported clip/cull distances",
                unsupported);
  }
  StoredPipelineSettings settings;
  settings.contraction_allowed = !REXCVAR_GET(spirv_pixel_shader_no_contraction);
  settings.depth_float24_convert =
      REXCVAR_GET(depth_float24_convert_in_pixel_shader) && device.sample_rate_shading;
  settings.depth_float24_round = REXCVAR_GET(depth_float24_round);
  const size_t other_settings = std::erase_if(stored, [&](const auto& entry) {
    return !IsStoredPipelineCurrent(entry.description.pixel_shader_hash,
                                    entry.description.pixel_shader_modification, settings);
  });
  if (other_settings) {
    REXGPU_INFO("Native renderer: {} stored pipelines are of other settings, not created",
                other_settings);
  }
  for (NativePipelineStoredDescription& entry : stored) {
    VkFormat& depth = entry.description.render_pass.depth;
    depth = StoredDepthFormatHere(depth, device.depth_unorm24, device.depth_float24);
  }

  ReadPassPipelines();
  const uint32_t progress_total = uint32_t(stored.size() + stored_passes_.size());
  progress_ahead_.store(progress_total, std::memory_order_relaxed);
  progress_total_.store(progress_total, std::memory_order_release);

  // Their translations, in parallel.
  uint64_t start_ticks = rex::chrono::Clock::QueryHostTickCount();
  {
    std::vector<std::pair<vulkan::VulkanShader*, uint64_t>> translations;
    for (const NativePipelineStoredDescription& stored_description : stored) {
      const NativePipelineDescription& description = stored_description.description;
      if (vulkan::VulkanShader* vertex_shader =
              shaders_->Find(xenos::ShaderType::kVertex, description.vertex_shader_hash)) {
        translations.emplace_back(vertex_shader, description.vertex_shader_modification);
      }
      if (description.pixel_shader_hash) {
        if (vulkan::VulkanShader* pixel_shader =
                shaders_->Find(xenos::ShaderType::kPixel, description.pixel_shader_hash)) {
          translations.emplace_back(pixel_shader, description.pixel_shader_modification);
        }
      }
    }
    shaders_->TranslateBatch(translations);
  }

  // Every stored pipeline, queued for the workers: all the threads, the title
  // doesn't run yet.
  SetBoost(true);
  size_t queued = 0, failed = 0;
  std::vector<NativePipelineDescription> awaiting;
  for (const NativePipelineStoredDescription& stored_description : stored) {
    // However this one ends.
    struct ProgressStep {
      std::atomic<uint32_t>& ahead;
      ~ProgressStep() { ahead.fetch_sub(1, std::memory_order_release); }
    } progress_step{progress_ahead_};
    const NativePipelineDescription& description = stored_description.description;
    if (description.pixel_shader_hash) {
      pixel_variants_.Add(description.pixel_shader_hash, description.pixel_shader_modification,
                          description.render_pass);
    }
    switch (QueueStoredPipeline(description, false)) {
      case Queued::kYes:
        ++queued;
        break;
      case Queued::kNoShader:
        awaiting.push_back(description);
        break;
      default:
        ++failed;
        break;
    }
  }
  warmup_count_ = queued;
  warmup_start_ = std::chrono::steady_clock::now();
  // Here, while the workers create the game's.
  MakePassPipelines(device.scale4);
  if (blocking) {
    pipelines_->AwaitIdle();
  }
  if (!stored.empty()) {
    REXGPU_INFO(
        "Native renderer: {} stored pipelines queued in {} ms ({} with a shader not stored, {} "
        "failed), the driver's cache {} bytes",
        queued,
        (rex::chrono::Clock::QueryHostTickCount() - start_ticks) * 1000 /
            rex::chrono::Clock::QueryHostTickFrequency(),
        awaiting.size(), failed, cache_data.size());
  }
  AwaitShaders(std::move(awaiting),
               GetShippedRecipesPath(GetShaderStorageFilePath(cache_root, title_id)));
}

PipelineStorage::Queued PipelineStorage::QueueStoredPipeline(
    const NativePipelineDescription& description, bool in_background) {
  vulkan::VulkanShader* vertex_shader =
      shaders_->Find(xenos::ShaderType::kVertex, description.vertex_shader_hash);
  vulkan::VulkanShader* pixel_shader =
      description.pixel_shader_hash
          ? shaders_->Find(xenos::ShaderType::kPixel, description.pixel_shader_hash)
          : nullptr;
  if (!vertex_shader || (description.pixel_shader_hash && !pixel_shader)) {
    return Queued::kNoShader;
  }
  bool vertex_pending = false, pixel_pending = false;
  auto translate = [&](vulkan::VulkanShader& shader, uint64_t modification, bool& pending) {
    return in_background ? shaders_->TranslateAhead(shader, modification, pending)
                         : shaders_->Translate(shader, modification);
  };
  vulkan::VulkanShader::VulkanTranslation* vertex_translation =
      translate(*vertex_shader, description.vertex_shader_modification, vertex_pending);
  vulkan::VulkanShader::VulkanTranslation* pixel_translation =
      pixel_shader ? translate(*pixel_shader, description.pixel_shader_modification, pixel_pending)
                   : nullptr;
  if (vertex_pending || pixel_pending) {
    return Queued::kNotYet;
  }
  if (!vertex_translation || (pixel_shader && !pixel_translation)) {
    return Queued::kFailed;
  }
  // The tessellation stages from the vertex shader's modification.
  SpirvShaderTranslator::Modification vertex_modification(description.vertex_shader_modification);
  Shader::HostVertexShaderType host_vertex_shader_type =
      vertex_modification.vertex.host_vertex_shader_type;
  VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
  VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
  if (Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type)) {
    auto tessellation_mode = xenos::TessellationMode(vertex_modification.vertex.tessellation_mode);
    tessellation_vertex_shader = pipelines_->GetTessellationVertexShader(
        tessellation_mode == xenos::TessellationMode::kAdaptive);
    tessellation_control_shader =
        pipelines_->GetTessellationControlShader(host_vertex_shader_type, tessellation_mode);
    if (tessellation_vertex_shader == VK_NULL_HANDLE ||
        tessellation_control_shader == VK_NULL_HANDLE) {
      return Queued::kFailed;
    }
  }
  const Pipelines::Layout* layout = pipelines_->GetLayout(
      uint32_t(vertex_shader->GetTextureBindingsAfterTranslation().size()),
      uint32_t(vertex_shader->GetSamplerBindingsAfterTranslation().size()),
      pixel_shader ? uint32_t(pixel_shader->GetTextureBindingsAfterTranslation().size()) : 0,
      pixel_shader ? uint32_t(pixel_shader->GetSamplerBindingsAfterTranslation().size()) : 0);
  if (!layout) {
    return Queued::kFailed;
  }
  VkShaderModule pixel_shader_module =
      pixel_translation ? pixel_translation->shader_module() : VK_NULL_HANDLE;
  if (!description.pixel_shader_hash && description.pixel_shader_modification) {
    pixel_shader_module =
        shaders_->GetDepthOnlyFloat24Shader(description.pixel_shader_modification == 2);
    if (pixel_shader_module == VK_NULL_HANDLE) {
      return Queued::kFailed;
    }
  }
  bool pending;
  pipelines_->GetPipeline(vertex_translation->shader_module(), pixel_shader_module,
                          tessellation_vertex_shader, tessellation_control_shader,
                          description.render_pass, *layout, description.state, true, 0, pending,
                          nullptr, nullptr, true);
  if (tessellation_vertex_shader == VK_NULL_HANDLE && !description.state.rasterizer_discard) {
    // For their combinations that aren't stored. The pixel shader's own
    // pipelines are, so its library is the least urgent.
    pipelines_->PrepareLibraries(vertex_translation->shader_module(), VK_NULL_HANDLE,
                                 description.render_pass, *layout, description.state);
    if (pixel_shader_module != VK_NULL_HANDLE && pipelines_->libraries_enabled()) {
      stored_pixel_shaders_.push_back({pixel_shader_module, layout, description.render_pass});
    }
  }
  return Queued::kYes;
}

bool PipelineStorage::HasShaders(const NativePipelineDescription& description) const {
  return shaders_->Find(xenos::ShaderType::kVertex, description.vertex_shader_hash) &&
         (!description.pixel_shader_hash ||
          shaders_->Find(xenos::ShaderType::kPixel, description.pixel_shader_hash));
}

void PipelineStorage::AwaitShaders(std::vector<NativePipelineDescription> pipelines,
                                   const std::filesystem::path& recipes_path) {
  awaiting_ = std::move(pipelines);
  for (const NativePipelineDescription& description : awaiting_) {
    if (!shaders_->Find(xenos::ShaderType::kVertex, description.vertex_shader_hash)) {
      awaited_shaders_.insert(description.vertex_shader_hash);
    }
    if (description.pixel_shader_hash &&
        !shaders_->Find(xenos::ShaderType::kPixel, description.pixel_shader_hash)) {
      awaited_shaders_.insert(description.pixel_shader_hash);
    }
  }
  if (!awaiting_.empty()) {
    if (auto recipes = ShaderRecipes::Load(recipes_path)) {
      for (ShaderRecipe& recipe : recipes->shaders) {
        if (!recipe.pixel && awaited_shaders_.contains(recipe.hash)) {
          awaited_recipes_.emplace(recipe.key, std::move(recipe));
        }
      }
    }
  }
  prepares_shaders_.store(!awaiting_.empty() || pipelines_->libraries_enabled(),
                          std::memory_order_relaxed);
}

void PipelineStorage::SetBoost(bool boost) {
  boost_ = boost;
  shaders_->SetAheadBoost(boost);
  pipelines_->SetBoost(boost);
}

void PipelineStorage::PrepareShader(const CreatedShader& shader) {
  if (pipeline_cache_path_.empty()) {
    return;  // Not loaded.
  }
  if (!awaiting_.empty()) {
    PrepareAwaitedShader(shader);
  }
  if (!pipelines_->libraries_enabled()) {
    prepares_shaders_.store(!awaiting_.empty(), std::memory_order_relaxed);
  } else if (shader.pixel_registers) {
    const uint64_t hash = XXH3_64bits(shader.ucode.data(), shader.ucode.size_bytes());
    // One drawn with before has its variants already.
    if (!pixel_variants_.IsKnown(hash) && created_hashes_.insert(hash).second) {
      created_.push_back({{shader.ucode.begin(), shader.ucode.end()}, *shader.pixel_registers});
    }
  }
  UpdatePreparingCount();
}

void PipelineStorage::PrepareVariants() {
  const auto end = std::chrono::steady_clock::now() + (boost_ ? kPrepareTimeBoosted : kPrepareTime);
  while (!created_.empty() && std::chrono::steady_clock::now() < end) {
    const CreatedPixelShader& created = created_.front();
    if (vulkan::VulkanShader* shader = shaders_->Load(
            xenos::ShaderType::kPixel, created.ucode.data(), uint32_t(created.ucode.size()))) {
      uint32_t rank = 0;
      for (const PixelVariants::Surroundings& surroundings : pixel_variants_.Get(
               shader->writes_color_targets(), shader->implicit_early_z_write_allowed())) {
        likely_variants_.push_back(
            {shader, PixelVariants::GetModification(surroundings, *shader, created.registers),
             surroundings.render_pass, rank++});
      }
    }
    created_.pop_front();
  }
  if (likely_variants_.empty()) {
    return;
  }
  std::erase_if(likely_variants_, [this, end](const LikelyVariant& variant) {
    if (std::chrono::steady_clock::now() >= end) {
      return false;
    }
    bool pending = false;
    vulkan::VulkanShader::VulkanTranslation* translation =
        shaders_->TranslateAhead(*variant.shader, variant.modification, pending);
    if (pending) {
      return false;
    }
    const Pipelines::Layout* layout =
        translation
            ? pipelines_->GetLayout(
                  0, 0, uint32_t(variant.shader->GetTextureBindingsAfterTranslation().size()),
                  uint32_t(variant.shader->GetSamplerBindingsAfterTranslation().size()))
            : nullptr;
    if (layout) {
      pipelines_->PrepareLibraries(VK_NULL_HANDLE, translation->shader_module(),
                                   variant.render_pass, *layout, PipelineState{}, variant.rank);
      ++likely_variant_count_;
    }
    return true;
  });
  if (likely_variants_.empty() && created_.empty()) {
    REXGPU_INFO("Native renderer: {} variants of new pixel shaders queued ahead of their draws",
                likely_variant_count_);
    likely_variant_count_ = 0;
  }
}

void PipelineStorage::PrepareStoredPixelShaders() {
  // A few at a time, so what a new level creates doesn't queue behind them, and
  // never while a loading screen is held.
  if (boost_ || !created_.empty() || !likely_variants_.empty() || pipelines_->warmup_left()) {
    return;
  }
  while (!stored_pixel_shaders_.empty() &&
         pipelines_->libraries_left() < kStoredPixelShadersAtOnce) {
    const StoredPixelShader& shader = stored_pixel_shaders_.front();
    pipelines_->PrepareLibraries(VK_NULL_HANDLE, shader.module, shader.render_pass, *shader.layout,
                                 PipelineState{}, PixelVariants::kMaxPerShader);
    stored_pixel_shaders_.pop_front();
  }
}

void PipelineStorage::PrepareAwaitedShader(const CreatedShader& created) {
  const bool pixel = created.pixel;
  const std::span<const uint32_t> ucode = created.ucode;
  bool prepared = false;
  auto prepare = [&](std::span<const uint32_t> words, uint64_t hash) {
    if (!awaited_shaders_.erase(hash)) {
      return;
    }
    if (const vulkan::VulkanShader* shader =
            shaders_->Load(pixel ? xenos::ShaderType::kPixel : xenos::ShaderType::kVertex,
                           words.data(), uint32_t(words.size()))) {
      StoreShader(*shader);
      ++prepared_shader_count_;
      prepared = true;
    }
  };
  prepare(ucode, XXH3_64bits(ucode.data(), ucode.size_bytes()));
  if (!pixel && !awaited_recipes_.empty()) {
    const auto [first, last] = awaited_recipes_.equal_range(GetCreatedShaderKey(false, ucode));
    for (auto it = first; it != last; ++it) {
      std::vector<uint32_t> words(ucode.begin(), ucode.end());
      if (it->second.Apply(words)) {
        prepare(words, it->second.hash);
      }
    }
  }
  if (!prepared) {
    return;
  }
  const auto ready = std::partition(
      awaiting_.begin(), awaiting_.end(),
      [this](const NativePipelineDescription& description) { return !HasShaders(description); });
  prepared_.insert(prepared_.end(), ready, awaiting_.end());
  awaiting_.erase(ready, awaiting_.end());
}

void PipelineStorage::QueuePreparedPipelines() {
  if (prepared_.empty()) {
    return;
  }
  std::erase_if(prepared_, [this](const NativePipelineDescription& description) {
    const Queued queued = QueueStoredPipeline(description, true);
    prepared_pipeline_count_ += uint32_t(queued == Queued::kYes);
    return queued != Queued::kNotYet;
  });
  if (prepared_.empty()) {
    REXGPU_INFO(
        "Native renderer: {} shaders known when the title created them, {} stored pipelines "
        "queued ahead of their draws, {} still wait",
        prepared_shader_count_, prepared_pipeline_count_, awaiting_.size());
    prepared_shader_count_ = 0;
    prepared_pipeline_count_ = 0;
  }
}

void PipelineStorage::StoreShader(const Shader& shader) {
  if (!writer_.is_active()) {
    return;
  }
  // Once per storage: the index is that of the storage it was written to.
  if (const_cast<Shader&>(shader).try_set_ucode_storage_index(writer_.storage_index())) {
    writer_.QueueShaderWrite(&shader);
  }
}

void PipelineStorage::StorePipeline(const NativePipelineDescription& description) {
  if (description.pixel_shader_hash) {
    pixel_variants_.Add(description.pixel_shader_hash, description.pixel_shader_modification,
                        description.render_pass);
  }
  if (!writer_.is_active()) {
    return;
  }
  NativePipelineStoredDescription stored;
  stored.description_hash = XXH3_64bits(&description, sizeof(description));
  std::memcpy(&stored.description, &description, sizeof(description));
  writer_.QueuePipelineWrite(stored);
}

}  // namespace rex::graphics::native
