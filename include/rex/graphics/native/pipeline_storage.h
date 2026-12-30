/**
 * @file        graphics/native/pipeline_storage.h
 * @brief       Native renderer: pipelines kept on disk and created again at start
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              After VulkanPipelineCache's shader storage (Xenia, Copyright 2022 Ben Vanik,
 *              BSD license), on the SDK's ShaderStorageWriter.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/graphics/created_shader.h>
#include <rex/graphics/native/draw_state.h>
#include <rex/graphics/native/pass_pipelines.h>
#include <rex/graphics/native/pipelines.h>
#include <rex/graphics/native/pixel_variants.h>
#include <rex/graphics/pipeline/shader/recipes.h>
#include <rex/graphics/pipeline/shader/storage.h>
#include <rex/graphics/vulkan/pipeline_cache_file.h>

namespace rex::graphics {
class Shader;
namespace vulkan {
class VulkanShader;
}  // namespace vulkan
}  // namespace rex::graphics

namespace rex::graphics::native {

class Shaders;

// What a pipeline is made of, without this run's handles: the guest shaders
// by their microcode hash and their modifications (which also give the
// tessellation stages), the draw render pass and the pipeline state. Stored
// as memory: no implicit padding.
struct NativePipelineDescription {
  uint64_t vertex_shader_hash;
  uint64_t vertex_shader_modification;
  // 0: none (depth only, or nothing rasterized); the modification then names
  // the host's depth-only float24 shader: 0 none, 1 truncating, 2 rounding.
  uint64_t pixel_shader_hash;
  uint64_t pixel_shader_modification;
  Pipelines::RenderPassKey render_pass;
  PipelineState state;
  uint8_t padding[8 - (sizeof(Pipelines::RenderPassKey) + sizeof(PipelineState)) % 8];

  // Any change to this, to PipelineState or to RenderPassKey changes it (and
  // drops what players have collected).
  static constexpr uint32_t kVersion = 0x20261110;
};
// The layout of kVersion, field by field: when one of these fails, the stored
// files hold something else, and kVersion must change with it.
static_assert(sizeof(PipelineState) == 53 && offsetof(PipelineState, depth_bias) == 8 &&
              offsetof(PipelineState, stencil_front) == 13 &&
              offsetof(PipelineState, color) == 21 && sizeof(PipelineState::ColorTarget) == 8);
static_assert(sizeof(Pipelines::RenderPassKey) == 24 &&
              offsetof(Pipelines::RenderPassKey, depth) == 16 &&
              offsetof(Pipelines::RenderPassKey, samples) == 20);
static_assert(sizeof(NativePipelineDescription) == 112 &&
              offsetof(NativePipelineDescription, render_pass) == 32 &&
              offsetof(NativePipelineDescription, state) == 56);
static_assert(sizeof(NativePipelineDescription) ==
                  sizeof(uint64_t) * 4 + sizeof(Pipelines::RenderPassKey) +
                      sizeof(PipelineState) +
                      sizeof(NativePipelineDescription::padding),
              "NativePipelineDescription is stored and hashed as memory");

class Composites;
class EdramTransfers;
class ResolvePass;

struct NativePipelineStoredDescription {
  uint64_t description_hash;
  NativePipelineDescription description;
};

// The guest shaders in the SDK's shader storage (<title>.xsh, shared with the
// other backends) and the native pipelines in <title>.native.vk.xpso, plus
// the driver's pipeline cache in <title>.native.<GPU>.vk.bin and the pipelines
// of the renderer's own passes in <title>.native.<GPU>.passes (local). Load creates
// every stored pipeline in the background (Pipelines' workers); a draw that
// needs one before it is done waits for it as for any other. Command
// processor thread only.
class PipelineStorage {
 public:
  PipelineStorage() = default;
  PipelineStorage(const PipelineStorage&) = delete;
  PipelineStorage& operator=(const PipelineStorage&) = delete;
  ~PipelineStorage();

  void Initialize(Shaders& shaders, Pipelines& pipelines);
  // The renderer's passes whose pipelines are remembered as well, kept until
  // Shutdown; null: not that one.
  struct Passes {
    EdramTransfers* transfers = nullptr;
    ResolvePass* resolve = nullptr;
    Composites* composites = nullptr;
  };
  void SetPasses(const Passes& passes) { passes_ = passes; }
  // Saves and closes the storage open (if any).
  void Shutdown();

  // The device the pipelines are for.
  struct Device {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    bool sample_rate_shading = false;
    // What the guest's D24S8 and D24FS8 are drawn with.
    VkFormat depth_unorm24 = VK_FORMAT_UNDEFINED;
    VkFormat depth_float24 = VK_FORMAT_UNDEFINED;
    // The renderer's resolution scale, in quarters.
    uint32_t scale4 = kScale4Min;
  };

  // Opens the title's storage (closing the one open), loads its shaders and
  // queues its pipelines; blocking: also waits until they are created.
  void Load(const std::filesystem::path& cache_root, uint32_t title_id, const Device& device,
            bool blocking);

  // Of the last Load's pipelines, the passes' included. Any thread.
  void GetProgress(uint32_t& done, uint32_t& total) const {
    total = progress_total_.load(std::memory_order_acquire);
    // First what isn't handed to the workers: one being handed over is counted
    // twice then, not missed.
    uint32_t left = progress_ahead_.load(std::memory_order_acquire);
    if (total) {
      left += pipelines_->warmup_left();
    }
    done = total - std::min(left, total);
  }

  bool is_active() const { return writer_.is_active(); }
  // A shader a draw uses, written once per storage.
  void StoreShader(const Shader& shader);
  // A pipeline a draw has just requested for the first time.
  void StorePipeline(const NativePipelineDescription& description);

  // Whether PrepareShader does anything: some stored pipelines wait for a
  // shader that isn't stored, or shaders are compiled into libraries. Any
  // thread.
  bool prepares_shaders() const { return prepares_shaders_.load(std::memory_order_relaxed); }
  // The title has created a shader. What draws will use of it is stored, and
  // the stored pipelines that waited for it are made in the background, before
  // their first draws. A pixel shader without any is compiled alone, in the
  // variants draws are likely to ask for.
  void PrepareShader(const CreatedShader& shader);
  // Of all this, what isn't made yet, the stored pipelines included. Any
  // thread.
  uint32_t GetPendingCount() const {
    return pipelines_ ? preparing_count_.load(std::memory_order_acquire) +
                            pipelines_->warmup_left() + pipelines_->libraries_left()
                      : 0;
  }
  // The title waits for it now: made faster. So does Load, until the title's
  // first frame.
  void SetBoost(bool boost);

  // Flush shader and pipeline descriptions periodically. After new pipelines,
  // while the pipeline workers are idle, save a bounded driver cache in the
  // background.
  void OnFrameEnd();

 private:
  struct SaveResult {
    // Written, or the same bytes as the file already holds.
    bool saved = false;
    vulkan::PipelineCacheFileStamp stamp;
    // The driver's cache size, also when it was over the limit.
    size_t cache_size = 0;
  };
  // Snapshots the driver's cache (any thread: Vulkan synchronizes it; not while
  // it is replaced) and writes it unless it is the file's bytes (`last`).
  static SaveResult SaveDriverCache(Pipelines& pipelines, const std::filesystem::path& path,
                                    size_t max_size, const vulkan::PipelineCacheFileStamp& last,
                                    uint64_t base_size);
  // The driver's cache file of this GPU, or nothing when it is to start empty.
  std::vector<uint8_t> ReadDriverCache();
  void FlushDriverCache();
  enum class Queued {
    kYes,
    kNoShader,
    kFailed,
    // In the background: its shaders are being translated.
    kNotYet,
  };
  // Hands a stored pipeline to the workers. Its translations are made on the
  // calling thread if they aren't yet, or, in the background, after those the
  // draws wait for.
  Queued QueueStoredPipeline(const NativePipelineDescription& description, bool in_background);
  bool HasShaders(const NativePipelineDescription& description) const;
  // The stored pipelines without their shaders, and how to know these when the
  // title creates them.
  void AwaitShaders(std::vector<NativePipelineDescription> pipelines,
                    const std::filesystem::path& recipes_path);
  void PrepareAwaitedShader(const CreatedShader& shader);
  void QueuePreparedPipelines();
  // Chooses the variants of created pixel shaders, for a limited time, and
  // queues those translated.
  void PrepareVariants();
  // The libraries of stored_pixel_shaders_, when nothing else is left.
  void PrepareStoredPixelShaders();
  void FinishSave();
  // The passes' pipelines used in earlier runs, made on this thread.
  void ReadPassPipelines();
  void MakePassPipelines(uint32_t scale4);
  void SetPassPipelineCache(VkPipelineCache pipeline_cache);
  // Of the passes, made so far.
  size_t PassPipelineCount() const;
  // The passes' file when it is to change: empty otherwise. Remembers it as
  // written.
  std::vector<uint8_t> TakePassPipelinesToSave();
  // Of all pipelines: another count than at the last save, something to save.
  uint64_t RequestCount() const {
    return pipelines_->pipeline_request_count() + PassPipelineCount();
  }

  Shaders* shaders_ = nullptr;
  Pipelines* pipelines_ = nullptr;
  ShaderStorageWriter<NativePipelineStoredDescription> writer_;
  Passes passes_;
  std::filesystem::path pipeline_cache_path_;
  std::filesystem::path pass_pipelines_path_;
  // What the passes' file holds.
  std::vector<PassPipelineKey> stored_passes_;
  std::chrono::steady_clock::time_point last_save_;
  std::chrono::steady_clock::time_point last_description_flush_;
  uint64_t saved_pipeline_count_ = 0;
  uint64_t saving_pipeline_count_ = 0;
  // The bytes of the driver cache file, as loaded or last written: the warm-up
  // recreates every stored pipeline, which alone changes nothing to save.
  vulkan::PipelineCacheFileStamp saved_cache_stamp_;
  // PipelineCacheFileTag::base_size to write; 0 while this session's cache
  // started empty: the size written is then the base.
  uint64_t driver_cache_base_size_ = 0;
  bool logged_large_cache_ = false;
  // The stored pipelines queued at Load, logged once all are created.
  uint32_t warmup_count_ = 0;
  // GetProgress: all, and those neither made nor handed to the workers yet.
  std::atomic<uint32_t> progress_total_{0};
  std::atomic<uint32_t> progress_ahead_{0};
  std::chrono::steady_clock::time_point warmup_start_;
  std::future<SaveResult> saver_;

  // Stored pipelines without their shaders, and those shaders' hashes.
  std::vector<NativePipelineDescription> awaiting_;
  std::unordered_set<uint64_t> awaited_shaders_;
  // Of awaited vertex shaders, by ShaderRecipe::key.
  std::unordered_multimap<uint64_t, ShaderRecipe> awaited_recipes_;
  // True until the first Load says otherwise: the title may be faster.
  std::atomic<bool> prepares_shaders_{true};
  // Their shaders have come: being translated.
  std::vector<NativePipelineDescription> prepared_;
  uint32_t prepared_shader_count_ = 0;
  uint32_t prepared_pipeline_count_ = 0;

  // The variants drawn with, and those made ahead of the draws.
  PixelVariants pixel_variants_;
  struct CreatedPixelShader {
    std::vector<uint32_t> ucode;
    CreatedPixelShaderRegisters registers;
  };
  std::deque<CreatedPixelShader> created_;
  // Of all in created_, once each: titles create them again in every level.
  std::unordered_set<uint64_t> created_hashes_;
  struct LikelyVariant {
    vulkan::VulkanShader* shader;
    uint64_t modification;
    Pipelines::RenderPassKey render_pass;
    // Among those of the shader, the likeliest first.
    uint32_t rank;
  };
  // Being translated.
  std::vector<LikelyVariant> likely_variants_;
  uint32_t likely_variant_count_ = 0;
  // Of the stored pipelines, their libraries not asked for yet.
  static constexpr uint32_t kStoredPixelShadersAtOnce = 8;
  struct StoredPixelShader {
    VkShaderModule module;
    const Pipelines::Layout* layout;
    Pipelines::RenderPassKey render_pass;
  };
  std::deque<StoredPixelShader> stored_pixel_shaders_;
  // Of prepared_, created_ and likely_variants_.
  std::atomic<uint32_t> preparing_count_{0};
  void UpdatePreparingCount() {
    preparing_count_.store(uint32_t(prepared_.size() + created_.size() + likely_variants_.size()),
                           std::memory_order_release);
  }
  bool boost_ = false;
  uint32_t logged_linked_count_ = 0;
};

}  // namespace rex::graphics::native
