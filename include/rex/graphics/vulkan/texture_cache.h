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
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/pipeline/texture/cache.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/graphics/vulkan/shared_memory.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/mem_alloc.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor;

class VulkanTextureCache final : public TextureCache {
 public:
  // Sampler parameters that can be directly converted to a host sampler or used
  // for checking whether samplers bindings are up to date.
  union SamplerParameters {
    uint32_t value;
    struct {
      xenos::ClampMode clamp_x : 3;         // 3
      xenos::ClampMode clamp_y : 3;         // 6
      xenos::ClampMode clamp_z : 3;         // 9
      xenos::BorderColor border_color : 2;  // 11
      uint32_t mag_linear : 1;              // 12
      uint32_t min_linear : 1;              // 13
      uint32_t mip_linear : 1;              // 14
      xenos::AnisoFilter aniso_filter : 3;  // 17
      uint32_t mip_min_level : 4;           // 21
      uint32_t mip_base_map : 1;            // 22
      // Force the border color alpha to 1.0 (only meaningful with a border
      // clamp mode).
      uint32_t force_bc_w_to_max : 1;  // 23
      // Maximum mip level is in the texture resource itself, but mip_base_map
      // limits fetching to mip_min_level (level 0 when the base is available).
    };

    SamplerParameters() : value(0) { static_assert_size(*this, sizeof(value)); }
    struct Hasher {
      size_t operator()(const SamplerParameters& parameters) const {
        return std::hash<uint32_t>{}(parameters.value);
      }
    };
    bool operator==(const SamplerParameters& parameters) const { return value == parameters.value; }
    bool operator!=(const SamplerParameters& parameters) const { return value != parameters.value; }
  };

  // Transient descriptor set layouts must be initialized in the command
  // processor.
  static std::unique_ptr<VulkanTextureCache> Create(
      const RegisterFile& register_file, VulkanSharedMemory& shared_memory,
      uint32_t draw_resolution_scale_x, uint32_t draw_resolution_scale_y,
      VulkanCommandProcessor& command_processor,
      VkPipelineStageFlags guest_shader_pipeline_stages) {
    std::unique_ptr<VulkanTextureCache> texture_cache(new VulkanTextureCache(
        register_file, shared_memory, draw_resolution_scale_x, draw_resolution_scale_y,
        command_processor, guest_shader_pipeline_stages));
    if (!texture_cache->Initialize()) {
      return nullptr;
    }
    return std::move(texture_cache);
  }

  ~VulkanTextureCache();

  void CompletedSubmissionUpdated(uint64_t completed_submission_index) override;
  void BeginSubmission(uint64_t new_submission_index) override;
  void BeginFrame() override;
  void EndFrame();

  // Must be called within a frame - creates and untiles textures needed by
  // shaders, and enqueues transitioning them into the sampled usage. This may
  // bind compute pipelines (notifying the command processor about that), and
  // also since it may insert deferred barriers, before flushing the barriers
  // preceding host GPU work.
  void RequestTextures(uint32_t used_texture_mask) override;

  VkImageView GetActiveBindingOrNullImageView(uint32_t fetch_constant_index,
                                              xenos::FetchOpDimension dimension, bool is_signed);

  // Descriptor set (kStorageBufferCompute layout) binding the whole shared
  // memory buffer for compute load/store, or VK_NULL_HANDLE if the buffer
  // doesn't fit in maxStorageBufferRange. When valid, the byte offset into the
  // buffer must be supplied via push constants. Shared with resolve.
  VkDescriptorSet shared_memory_persistent_descriptor_set() const {
    return shared_memory_persistent_descriptor_set_;
  }

  // Fetch constants whose host image views have changed since the bits were
  // last reset, for reusing texture descriptor sets across draws when bindings
  // are unchanged. Accumulated whenever UpdateTextureBindingsImpl rewrites
  // bindings.
  uint32_t texture_bindings_changed() const { return texture_bindings_changed_; }
  void ResetTextureBindingsChanged(uint32_t mask) { texture_bindings_changed_ &= ~mask; }

  SamplerParameters GetSamplerParameters(const VulkanShader::SamplerBinding& binding) const;

  // Must be called for every used sampler at least once in a single submission,
  // and a submission must be open for this to be callable.
  // Returns:
  // - The sampler, if obtained successfully - and increases its last usage
  //   submission index - and has_overflown_out = false.
  // - VK_NULL_HANDLE and has_overflown_out = true if there's a total sampler
  //   count overflow in a submission that potentially hasn't completed yet.
  // - VK_NULL_HANDLE and has_overflown_out = false in case of a general failure
  //   to create a sampler.
  VkSampler UseSampler(SamplerParameters parameters, bool& has_overflown_out);
  // Returns the submission index to await (may be the current submission in
  // case of an overflow within a single submission - in this case, it must be
  // ended, and a new one must be started) in case of sampler count overflow, so
  // samplers may be freed, and UseSamplers may take their slots.
  uint64_t GetSubmissionToAwaitOnSamplerOverflow(uint32_t overflowed_sampler_count) const;

  // Returns the 2D view of the front buffer texture (for fragment shader
  // reading - the barrier will be pushed in the command processor if needed),
  // or VK_NULL_HANDLE in case of failure. May call LoadTextureData.
  // If swap_source_needs_rb_swap_out is not nullptr, writes whether the final
  // guest-to-host swizzle requires swapping red and blue (R <- B, B <- R) with
  // green preserved, which is needed by the presentation fallback path on
  // devices without imageViewFormatSwizzle.
  VkImageView RequestSwapTexture(uint32_t& width_scaled_out, uint32_t& height_scaled_out,
                                 xenos::TextureFormat& format_out,
                                 uint32_t* width_unscaled_out = nullptr,
                                 uint32_t* height_unscaled_out = nullptr,
                                 bool* swap_source_needs_rb_swap_out = nullptr);

  // Scaled resolve buffer management (for use by VulkanRenderTargetCache)
  // Simple non-overlapping buffer (fallback when sparse binding unavailable)
  struct ScaledResolveBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    uint64_t size = 0;
    uint64_t range_start_scaled = 0;
    uint64_t range_length_scaled = 0;
  };

  // Sparse buffer wrapper for overlapping 2GB windows
  class ScaledResolveSparseBuffer {
   public:
    explicit ScaledResolveSparseBuffer(VkBuffer buffer) : buffer_(buffer) {}

    VkBuffer buffer() const { return buffer_; }

   private:
    VkBuffer buffer_ = VK_NULL_HANDLE;
  };

  // Constants for sparse scaled resolve
  static constexpr uint32_t kScaledResolveHeapSizeLog2 = 24;  // 16MB heaps
  static constexpr uint32_t kScaledResolveHeapSize = uint32_t(1) << kScaledResolveHeapSizeLog2;
  static constexpr uint64_t kScaledResolveSparseBufferSize = uint64_t(2) << 30;  // 2GB per buffer

  // Public scaled resolve buffer methods for use by VulkanRenderTargetCache
  bool EnsureScaledResolveMemoryCommittedPublic(uint32_t start_unscaled, uint32_t length_unscaled,
                                                uint32_t length_scaled_alignment_log2 = 0) {
    return EnsureScaledResolveMemoryCommitted(start_unscaled, length_unscaled,
                                              length_scaled_alignment_log2);
  }

  bool MakeScaledResolveRangeCurrent(uint32_t start_unscaled, uint32_t length_unscaled,
                                     uint32_t length_scaled_alignment_log2 = 0);

  VkBuffer GetCurrentScaledResolveBuffer() const;

  // Returns the base scaled address that the current buffer starts at.
  // For sparse buffers: buffer N starts at N GB (N << 30)
  // For simple buffers: returns the buffer's range_start_scaled
  uint64_t GetCurrentScaledResolveBufferBaseOffset() const {
    if (sparse_scaled_resolve_supported_) {
      return uint64_t(scaled_resolve_current_buffer_index_) << 30;
    }
    if (scaled_resolve_current_buffer_index_ < scaled_resolve_buffers_.size()) {
      return scaled_resolve_buffers_[scaled_resolve_current_buffer_index_].range_start_scaled;
    }
    return 0;
  }

  // Size of the current scaled resolve buffer in bytes (rexglue addition for
  // checking that a range fits in the current buffer).
  uint64_t GetCurrentScaledResolveBufferSize() const {
    if (sparse_scaled_resolve_supported_) {
      return kScaledResolveSparseBufferSize;
    }
    if (scaled_resolve_current_buffer_index_ < scaled_resolve_buffers_.size()) {
      return scaled_resolve_buffers_[scaled_resolve_current_buffer_index_].range_length_scaled;
    }
    return 0;
  }

  size_t GetScaledResolveCurrentBufferIndex() const { return scaled_resolve_current_buffer_index_; }

  // The range specified in the last successful MakeScaledResolveRangeCurrent
  // call, in the scaled physical memory address space.
  uint64_t GetCurrentScaledResolveRangeStartScaled() const {
    return scaled_resolve_current_range_start_scaled_;
  }
  uint64_t GetCurrentScaledResolveRangeLengthScaled() const {
    return scaled_resolve_current_range_length_scaled_;
  }

  const ScaledResolveBuffer* GetScaledResolveBufferInfo(size_t index) const {
    if (index < scaled_resolve_buffers_.size()) {
      return &scaled_resolve_buffers_[index];
    }
    return nullptr;
  }

  // A surface just resolved without conversion, still in a render target image
  // (vulkan_resolve_into_textures). If a texture already exists for it (2D, one
  // level, tiled) of the resolve's size or up to 7 texels narrower or shorter
  // (a resolve covers whole 8x8 blocks, so a 960x540 surface is resolved as
  // 960x544), copies the texture's part of the image at (source_x, source_y)
  // into it and marks it up to date, so it isn't loaded again from the
  // resolved memory. red_blue_swap: the resolve swapped red and blue in memory
  // (the texture's views swap them back). The source image is transitioned
  // from the given usage to TRANSFER_SRC_OPTIMAL only if it's copied from.
  // Returns whether it was.
  bool CopyResolveIntoTexture(uint32_t dest_base, uint32_t dest_pitch_texels, uint32_t width,
                              uint32_t height, xenos::TextureFormat format,
                              xenos::Endian endianness, bool red_blue_swap, VkImage source_image,
                              VkPipelineStageFlags source_stage_mask,
                              VkAccessFlags source_access_mask, VkImageLayout source_layout,
                              uint32_t source_x, uint32_t source_y);

 protected:
  bool IsSignedVersionSeparateForFormat(TextureKey key) const override;
  bool IsScaledResolveSupportedForFormat(TextureKey key) const override;
  uint32_t GetHostFormatSwizzle(TextureKey key) const override;

  uint32_t GetMaxHostTextureWidthHeight(xenos::DataDimension dimension) const override;
  uint32_t GetMaxHostTextureDepthOrArraySize(xenos::DataDimension dimension) const override;

  std::unique_ptr<Texture> CreateTexture(TextureKey key) override;

  bool CanCreateReplacementTexture(TextureKey key) const override;
  bool IsReplacementDecompressed(TextureKey key) const override;
  std::unique_ptr<Texture> CreateReplacementTexture(
      TextureKey key, const texture_replacement::Image& image) override;

  bool EnsureScaledResolveMemoryCommitted(uint32_t start_unscaled, uint32_t length_unscaled,
                                          uint32_t length_scaled_alignment_log2 = 0) override;

  bool LoadTextureDataFromResidentMemoryImpl(Texture& texture, bool load_base,
                                             bool load_mips) override;

  void UpdateTextureBindingsImpl(uint32_t fetch_constant_mask) override;

 private:
  enum LoadDescriptorSetIndex {
    kLoadDescriptorSetIndexDestination,
    kLoadDescriptorSetIndexSource,
    kLoadDescriptorSetCount,
  };

  struct HostFormat {
    LoadShaderIndex load_shader;
    // Do NOT add integer formats to this - they are not filterable, can only be
    // read with ImageFetch, not ImageSample! Games that fetch fixed-point
    // formats are handled after sampling by scaling the normalized host value
    // back to the guest integer range (see GetIntegerScaleBits). Keep these as
    // sampled float/normalized views.
    VkFormat format;
    // Whether the format is block-compressed on the host (the host block size
    // matches the guest format block size in this case), and isn't decompressed
    // on load.
    bool block_compressed;

    // Set up dynamically based on what's supported by the device.
    bool linear_filterable;
  };

  struct HostFormatPair {
    HostFormat format_unsigned;
    HostFormat format_signed;
    // Mapping of Xenos swizzle components to Vulkan format components.
    uint32_t swizzle;
    // Whether the unsigned and the signed formats are compatible for one image
    // and the same image data (on a portability subset device, this should also
    // take imageViewFormatReinterpretation into account).
    bool unsigned_signed_compatible;
  };

  class VulkanTexture final : public Texture {
   public:
    enum class Usage {
      kUndefined,
      kTransferDestination,
      kGuestShaderSampled,
      kSwapSampled,
      // Written by a compute shader (vulkan_texture_load_direct).
      kComputeWrite,
      // Copied to a buffer (vulkan_texture_load_direct_verify).
      kTransferSource,
    };

    // Takes ownership of the image and its memory.
    explicit VulkanTexture(VulkanTextureCache& texture_cache, const TextureKey& key, VkImage image,
                           VmaAllocation allocation, bool track_usage = true);
    ~VulkanTexture();

    VkImage image() const { return image_; }

    // Doesn't transition (the caller must insert the barrier).
    Usage SetUsage(Usage new_usage) {
      Usage old_usage = usage_;
      usage_ = new_usage;
      return old_usage;
    }

    VkImageView GetView(bool is_signed, uint32_t host_swizzle, bool is_array = true);
    VkImageView GetOrCreate3DAs2DImageView(bool is_signed, uint32_t host_swizzle);
    void Refresh3DAs2D();

    // Red and blue are stored the other way around than the guest memory has
    // them (copied from a render target for a resolve that swapped them,
    // vulkan_resolve_into_textures): views swap them back.
    bool red_blue_swapped() const { return red_blue_swapped_; }
    void set_red_blue_swapped(bool swapped) { red_blue_swapped_ = swapped; }
    uint32_t ViewSwizzle(uint32_t host_swizzle) const {
      return red_blue_swapped_ ? SwapRedAndBlueSources(host_swizzle) : host_swizzle;
    }

    // vulkan_texture_load_direct: the image was created with the storage
    // usage and an unsigned integer view format, so loads can write it from
    // the load shader. The view and its descriptor are made on the first such
    // load.
    bool direct_load() const { return direct_load_; }
    void set_direct_load() { direct_load_ = true; }
    VkImageView direct_load_view() const { return direct_load_view_; }
    VkDescriptorSet direct_load_descriptor_set() const { return direct_load_descriptor_set_; }
    void SetDirectLoadBindings(VkImageView view, VkDescriptorPool pool, VkDescriptorSet set) {
      direct_load_view_ = view;
      direct_load_descriptor_pool_ = pool;
      direct_load_descriptor_set_ = set;
    }

   private:
    union ViewKey {
      uint32_t key;
      struct {
        uint32_t is_signed_separate_view : 1;
        uint32_t host_swizzle : 12;
        uint32_t is_array : 1;
      };

      ViewKey() : key(0) { static_assert_size(*this, sizeof(key)); }

      struct Hasher {
        size_t operator()(const ViewKey& key) const {
          return std::hash<decltype(key.key)>{}(key.key);
        }
      };
      bool operator==(const ViewKey& other_key) const { return key == other_key.key; }
      bool operator!=(const ViewKey& other_key) const { return !(*this == other_key); }
    };

    static constexpr VkComponentSwizzle GetComponentSwizzle(uint32_t texture_swizzle,
                                                            uint32_t component_index) {
      xenos::XE_GPU_TEXTURE_SWIZZLE texture_component_swizzle =
          xenos::XE_GPU_TEXTURE_SWIZZLE((texture_swizzle >> (3 * component_index)) & 0b111);
      if (texture_component_swizzle == xenos::XE_GPU_TEXTURE_SWIZZLE(component_index)) {
        // The portability subset requires all swizzles to be IDENTITY, return
        // IDENTITY specifically, not R, G, B, A.
        return VK_COMPONENT_SWIZZLE_IDENTITY;
      }
      switch (texture_component_swizzle) {
        case xenos::XE_GPU_TEXTURE_SWIZZLE_R:
          return VK_COMPONENT_SWIZZLE_R;
        case xenos::XE_GPU_TEXTURE_SWIZZLE_G:
          return VK_COMPONENT_SWIZZLE_G;
        case xenos::XE_GPU_TEXTURE_SWIZZLE_B:
          return VK_COMPONENT_SWIZZLE_B;
        case xenos::XE_GPU_TEXTURE_SWIZZLE_A:
          return VK_COMPONENT_SWIZZLE_A;
        case xenos::XE_GPU_TEXTURE_SWIZZLE_0:
          return VK_COMPONENT_SWIZZLE_ZERO;
        case xenos::XE_GPU_TEXTURE_SWIZZLE_1:
          return VK_COMPONENT_SWIZZLE_ONE;
        default:
          // An invalid value.
          return VK_COMPONENT_SWIZZLE_IDENTITY;
      }
    }

    VkImage image_;
    VmaAllocation allocation_;

    Usage usage_ = Usage::kUndefined;
    bool red_blue_swapped_ = false;

    bool direct_load_ = false;
    VkImageView direct_load_view_ = VK_NULL_HANDLE;
    VkDescriptorPool direct_load_descriptor_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet direct_load_descriptor_set_ = VK_NULL_HANDLE;

    std::unordered_map<ViewKey, VkImageView, ViewKey::Hasher> views_;
    std::unique_ptr<VulkanTexture> texture_3d_as_2d_;
    VkImageView image_view_3d_as_2d_unsigned_ = VK_NULL_HANDLE;
    VkImageView image_view_3d_as_2d_signed_ = VK_NULL_HANDLE;
  };

  struct VulkanTextureBinding {
    VkImageView image_view_unsigned;
    VkImageView image_view_signed;

    VulkanTextureBinding() { Reset(); }

    void Reset() {
      image_view_unsigned = VK_NULL_HANDLE;
      image_view_signed = VK_NULL_HANDLE;
    }
  };

  struct Sampler {
    VkSampler sampler;
    bool uses_custom_border_color;
    uint64_t last_usage_submission;
    std::pair<const SamplerParameters, Sampler>* used_previous;
    std::pair<const SamplerParameters, Sampler>* used_next;
  };

  static constexpr bool AreDimensionsCompatible(xenos::FetchOpDimension binding_dimension,
                                                xenos::DataDimension resource_dimension) {
    switch (binding_dimension) {
      case xenos::FetchOpDimension::k1D:
      case xenos::FetchOpDimension::k2D:
        return resource_dimension == xenos::DataDimension::k1D ||
               resource_dimension == xenos::DataDimension::k2DOrStacked ||
               resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::k3DOrStacked:
        return resource_dimension == xenos::DataDimension::k3D;
      case xenos::FetchOpDimension::kCube:
        return resource_dimension == xenos::DataDimension::kCube;
      default:
        return false;
    }
  }

  explicit VulkanTextureCache(const RegisterFile& register_file, VulkanSharedMemory& shared_memory,
                              uint32_t draw_resolution_scale_x, uint32_t draw_resolution_scale_y,
                              VulkanCommandProcessor& command_processor,
                              VkPipelineStageFlags guest_shader_pipeline_stages);

  bool Initialize();

  const HostFormatPair& GetHostFormatPair(TextureKey key) const;

  // The image formats of a texture for the key: [0] the image's, [1] the
  // other view format of a mutable signed / unsigned pair, or undefined.
  void GetTextureImageFormats(TextureKey key, VkFormat (&formats)[2]) const;

  // Creates the image of a texture for the key, width x height with
  // mip_levels levels: the key's own size and levels for CreateTexture, a
  // replacement image's for CreateReplacementTexture. direct_load_kind is a
  // DirectLoadKind for an image that loads can write from a compute shader,
  // or -1.
  std::unique_ptr<VulkanTexture> CreateVulkanTexture(TextureKey key, uint32_t width,
                                                     uint32_t height, uint32_t mip_levels,
                                                     int direct_load_kind = -1);

  void GetTextureUsageMasks(VulkanTexture::Usage usage, VkPipelineStageFlags& stage_mask,
                            VkAccessFlags& access_mask, VkImageLayout& layout);
  // Marks the texture as used and pushes the barrier from its usage to
  // new_usage, also between two writes of the same usage.
  void TransitionTextureUsage(VulkanTexture& texture, VulkanTexture::Usage new_usage);

  // vulkan_texture_load_direct (see texture_load_scaled_direct.glsli).
  enum DirectLoadKind {
    kDirectLoad32bpb,
    kDirectLoad64bpb,
    kDirectLoadKindCount,
  };
  static constexpr VkFormat kDirectLoadViewFormats[kDirectLoadKindCount] = {
      VK_FORMAT_R32_UINT, VK_FORMAT_R16G16B16A16_UINT};
  // The kind of direct load for a texture created for the key, or -1 if its
  // loads go through the scratch buffer: resolution-scaled, tiled,
  // single-level, single-layer 2D, an uncompressed host format loaded by the
  // 32bpb or 64bpb shader that the device can create with the storage usage.
  int GetDirectLoadKind(TextureKey key);
  bool IsDirectLoadImageSupported(VkFormat format);
  // Records the load of the texture's base straight into its image. False,
  // with nothing recorded, if it can't be done that way.
  bool LoadTextureDataDirect(VulkanTexture& texture, DirectLoadKind kind,
                             const LoadShaderInfo& load_shader_info);
  bool EnsureDirectLoadBindings(VulkanTexture& texture, DirectLoadKind kind);
  // vulkan_texture_load_direct_verify: copies level 0 of the texture to a new
  // readback buffer (index 0 the scratch buffer path, 1 the direct one).
  bool ReadBackDirectLoadVerification(VulkanTexture& texture, uint32_t bytes_per_texel,
                                      uint32_t index);
  // Compares and frees the verifications of submissions up to the completed one.
  void CompareDirectLoadVerification(uint64_t completed_submission_index);

  xenos::ClampMode NormalizeClampMode(xenos::ClampMode clamp_mode) const;

  // Sparse scaled resolve helper functions
  bool InitializeSparseScaledResolve();
  void ShutdownSparseScaledResolve();
  size_t GetScaledResolveSparseBufferCount() const;
  std::array<size_t, 2> GetPossibleScaledResolveBufferIndices(uint64_t address_scaled) const;
  bool EnsureScaledResolveMemoryCommittedSparse(uint32_t start_unscaled, uint32_t length_unscaled,
                                                uint32_t length_scaled_alignment_log2);
  bool MakeScaledResolveRangeCurrentSparse(uint32_t start_unscaled, uint32_t length_unscaled,
                                           uint32_t length_scaled_alignment_log2);
  void BindHeapToOverlappingBuffers(uint32_t heap_index, VkDeviceMemory heap);

  VulkanCommandProcessor& command_processor_;
  VkPipelineStageFlags guest_shader_pipeline_stages_;

  // Using the Vulkan Memory Allocator because texture count in games is
  // naturally pretty much unbounded, while Vulkan implementations, especially
  // on Windows versions before 10, may have an allocation count limit as low as
  // 4096.
  VmaAllocator vma_allocator_ = VK_NULL_HANDLE;

  static const HostFormatPair kBestHostFormats[64];
  static const HostFormatPair kHostFormatGBGRUnaligned;
  static const HostFormatPair kHostFormatBGRGUnaligned;
  static const HostFormatPair kHostFormatDXT1Unaligned;
  static const HostFormatPair kHostFormatDXT2_3Unaligned;
  static const HostFormatPair kHostFormatDXT4_5Unaligned;
  static const HostFormatPair kHostFormatDXNUnaligned;
  static const HostFormatPair kHostFormatDXT5AUnaligned;
  HostFormatPair host_formats_[64];

  VkPipelineLayout load_pipeline_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, kLoadShaderCount> load_pipelines_{};
  std::array<VkPipeline, kLoadShaderCount> load_pipelines_scaled_{};

  // vulkan_texture_load_direct, read at startup; off when the device lacks
  // something it needs.
  bool direct_load_enabled_ = false;
  VkDescriptorSetLayout direct_load_descriptor_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout direct_load_pipeline_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, kDirectLoadKindCount> direct_load_pipelines_{};
  // Per-texture storage image descriptors, freed with the texture.
  std::vector<VkDescriptorPool> direct_load_descriptor_pools_;
  std::unordered_map<VkFormat, bool> direct_load_image_support_;
  // vulkan_texture_load_direct_verify: a direct load being compared with the
  // scratch buffer path once its submission has completed.
  struct DirectLoadVerification {
    uint64_t submission_index;
    std::array<VkBuffer, 2> buffers{};
    std::array<VmaAllocation, 2> allocations{};
    TextureKey key;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_texel;
  };
  std::vector<DirectLoadVerification> direct_load_verifications_;
  DirectLoadVerification direct_load_verification_pending_;
  uint32_t direct_load_verifications_in_frame_ = 0;
  uint64_t direct_load_verified_count_ = 0;
  uint64_t direct_load_mismatch_count_ = 0;

  // Persistent descriptor binding the whole shared memory buffer
  // (kStorageBufferCompute layout) for compute load/store, so per-operation
  // transient descriptors don't need to be allocated and written. Only created
  // when the buffer fits in maxStorageBufferRange. The byte offset into the
  // buffer is passed via push constants instead. Used as the source of texture
  // loads here, and shared as the destination of resolves in the render target
  // cache.
  VkDescriptorPool shared_memory_persistent_descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet shared_memory_persistent_descriptor_set_ = VK_NULL_HANDLE;

  // Accumulated mask of fetch constants whose host image views were rewritten,
  // consumed by the command processor to decide texture descriptor set reuse.
  uint32_t texture_bindings_changed_ = 0;

  // If both images can be placed in the same allocation, it's one allocation,
  // otherwise it's two separate.
  std::array<VkDeviceMemory, 2> null_images_memory_{};
  VkImage null_image_2d_array_cube_ = VK_NULL_HANDLE;
  VkImage null_image_3d_ = VK_NULL_HANDLE;
  VkImageView null_image_view_2d_array_ = VK_NULL_HANDLE;
  VkImageView null_image_view_cube_ = VK_NULL_HANDLE;
  VkImageView null_image_view_3d_ = VK_NULL_HANDLE;
  bool null_images_cleared_ = false;

  std::array<VulkanTextureBinding, xenos::kTextureFetchConstantCount> vulkan_texture_bindings_;

  // Unsupported texture formats used during this frame (for research and
  // testing).
  enum : uint8_t {
    kUnsupportedResourceBit = 1,
    kUnsupportedUnormBit = kUnsupportedResourceBit << 1,
    kUnsupportedSnormBit = kUnsupportedUnormBit << 1,
  };
  uint8_t unsupported_format_features_used_[64] = {};

  uint32_t sampler_max_count_;

  xenos::AnisoFilter max_anisotropy_;

  std::unordered_map<SamplerParameters, Sampler, SamplerParameters::Hasher> samplers_;
  std::pair<const SamplerParameters, Sampler>* sampler_used_first_ = nullptr;
  std::pair<const SamplerParameters, Sampler>* sampler_used_last_ = nullptr;
  uint32_t custom_border_color_sampler_count_ = 0;

  // Scaled resolve buffer storage (simple non-overlapping, fallback path)
  std::vector<ScaledResolveBuffer> scaled_resolve_buffers_;
  // Current scaled resolve range tracking
  uint64_t scaled_resolve_current_range_start_scaled_ = 0;
  uint64_t scaled_resolve_current_range_length_scaled_ = 0;
  size_t scaled_resolve_current_buffer_index_ = SIZE_MAX;

  // Sparse scaled resolve (overlapping 2GB windows)
  bool sparse_scaled_resolve_supported_ = false;
  // 2GB overlapping sparse buffers - buffer N covers [N GB ... (N+2) GB)
  // For 3x3 scale (4.5GB), need 4 buffers: 0:[0-2GB), 1:[1-3GB), 2:[2-4GB),
  // 3:[3-4.5GB)
  static constexpr size_t kMaxScaledResolveSparseBuffers =
      (uint64_t(SharedMemory::kBufferSize) * kMaxDrawResolutionScaleAlongAxis *
           kMaxDrawResolutionScaleAlongAxis -
       1) >>
      30;
  std::array<std::unique_ptr<ScaledResolveSparseBuffer>, kMaxScaledResolveSparseBuffers>
      scaled_resolve_sparse_buffers_;
  // 16MB heaps that can be mapped to multiple buffer regions
  std::vector<VkDeviceMemory> scaled_resolve_heaps_;
  uint32_t scaled_resolve_heap_count_ = 0;
  // Memory type for sparse allocations
  uint32_t scaled_resolve_memory_type_ = UINT32_MAX;

  // Staging buffers of replacement images (CreateReplacementTexture), each
  // destroyed once the submission copying from it has completed.
  struct ReplacementStagingBuffer {
    uint64_t submission_index;
    VkBuffer buffer;
    VmaAllocation allocation;
  };
  std::vector<ReplacementStagingBuffer> replacement_staging_buffers_;

  // Looks up again the bindings using the texture, whose views have to change
  // (its red and blue order did).
  void RebindTexture(const Texture& texture);

  // The texture size each resolved surface was last found with
  // (CopyResolveIntoTexture). Its texture may be up to 7 texels narrower and
  // shorter than the resolve, and trying all those sizes for every resolve of
  // every frame would cost more than the copy saves; a resolve with no texture
  // at any of them is tried again only once another texture has been created.
  struct ResolvedSurfaceSize {
    uint64_t resolve = 0;           // what CopyResolveIntoTexture identifies it by; 0: unused
    uint64_t textures_created = 0;  // when none was found: textures_created() then
    uint32_t width = 0;             // the texture's size; 0: none was found
    uint32_t height = 0;
  };
  std::array<ResolvedSurfaceSize, 64> resolved_surface_sizes_{};
};

}  // namespace rex::graphics::vulkan
