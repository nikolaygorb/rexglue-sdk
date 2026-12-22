// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once

#include <cstdint>
#include <unordered_map>

#include <rex/ui/vulkan/api.h>

namespace rex::graphics::native {

class Submitter;
class RenderTargets;
struct RenderTarget;

// Immutable lower depth bounds for the current host depth version. Reversed
// depth draws may reject whole quads strictly behind every depth in a tile.
// Only the auxiliary buffer is written (never the guest depth attachment).
class DepthBounds {
 public:
  DepthBounds() = default;
  DepthBounds(const DepthBounds&) = delete;
  DepthBounds& operator=(const DepthBounds&) = delete;
  ~DepthBounds();

  bool Initialize(Submitter& submitter);
  void Shutdown();
  VkBuffer buffer() const { return buffer_; }
  VkDeviceSize size() const { return buffer_size_; }

  // Prepared before binding the qualifying fragment pipeline. False means
  // the normal shader must be used. The bounds cover [0, width) x [0, height).
  bool Prepare(RenderTargets& targets, RenderTarget& source, VkExtent2D extent, uint64_t frame,
               bool allow_monotone_reuse);
  uint64_t TakeBuildCount() {
    uint64_t count = builds_;
    builds_ = 0;
    return count;
  }
  uint64_t TakeMonotoneReuseCount() {
    uint64_t count = monotone_reuses_;
    monotone_reuses_ = 0;
    return count;
  }

 private:
  struct Source {
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
  };
  const Source* GetSource(RenderTarget& target);

  Submitter* submitter_ = nullptr;
  VkBuffer buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
  VkDeviceSize buffer_size_ = 0;
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  std::unordered_map<uint64_t, Source> sources_;
  uint64_t cached_target_ = 0;
  uint64_t cached_version_ = 0;
  uint64_t cached_lower_bound_version_ = 0;
  uint64_t cached_frame_ = 0;
  VkExtent2D cached_extent_{};
  uint64_t builds_ = 0;
  uint64_t monotone_reuses_ = 0;
};

}  // namespace rex::graphics::native
