// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <rex/graphics/native/depth_bounds.h>

#include <algorithm>
#include <string>
#include <vector>

#include <rex/graphics/native/render_targets.h>
#include <rex/graphics/native/submission.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/vulkan/glsl_compile.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::native {
namespace util = ui::vulkan::util;
namespace {

constexpr uint32_t kTileSize = 1u << SpirvShaderTranslator::kNativeDepthBoundsTileShift;
constexpr uint32_t kHeaderWords = 4;
constexpr uint32_t kMaxSources = 64;

// Depth is D32_SFLOAT (positive normalized values). Unsigned integer minima
// preserve the exact float32 ordering. Invalid/NaN/out-of-range depths make
// the tile conservatively unusable for rejection. Padding outside the extent
// cannot be addressed by a real fragment of this draw.
constexpr char kBoundsShader[] = R"glsl(
#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_arithmetic : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform texture2D src;
layout(set = 0, binding = 1, std430) buffer Bounds {
  uint width;
  uint height;
  uint pitch;
  uint reserved;
  uint depth_min[];
} bounds;
layout(push_constant) uniform Constants {
  uint width;
  uint height;
  uint pitch;
} c;
shared uint tile_min;
void main() {
  if (gl_LocalInvocationIndex == 0u) {
    tile_min = 0x3f800000u;
  }
  barrier();
  uvec2 pixel = gl_GlobalInvocationID.xy;
  float z = 1.0;
  if (pixel.x < c.width && pixel.y < c.height) {
    z = texelFetch(src, ivec2(pixel), 0).r;
    // Include negative zero as zero, and suppress rejection if an invalid
    // depth can occur. The comparison also rejects unordered values.
    z = z > 0.0 && z <= 1.0 ? z : 0.0;
  }
  uint minimum = subgroupMin(floatBitsToUint(z));
  if (subgroupElect()) atomicMin(tile_min, minimum);
  barrier();
  if (gl_LocalInvocationIndex == 0u) {
    if (all(equal(gl_WorkGroupID.xy, uvec2(0)))) {
      bounds.width = c.width;
      bounds.height = c.height;
      bounds.pitch = c.pitch;
      bounds.reserved = 0u;
    }
    bounds.depth_min[gl_WorkGroupID.y * c.pitch + gl_WorkGroupID.x] = tile_min;
  }
}
)glsl";
static_assert(kTileSize == 8);

}  // namespace

DepthBounds::~DepthBounds() {
  Shutdown();
}

bool DepthBounds::Initialize(Submitter& submitter) {
  const auto* device = submitter.vulkan_device();
  const auto& properties = device->properties();
  const uint32_t shared_buffers = 1u << SpirvShaderTranslator::GetSharedMemoryStorageBufferCountLog2(
                                           properties.maxStorageBufferRange);
  if (!properties.shaderQuadControl || !properties.subgroupComputeArithmetic ||
      properties.maxPerStageDescriptorStorageBuffers <= shared_buffers) {
    return false;
  }
  submitter_ = &submitter;
  const auto& dfn = device->functions();
  VkDevice vk_device = device->device();
  // Cap the auxiliary buffer at 16 MiB and fall back for an oversized draw.
  constexpr VkDeviceSize kMaxBufferSize = 16 * 1024 * 1024;
  const uint64_t tiles_x = (uint64_t(properties.maxFramebufferWidth) + kTileSize - 1) / kTileSize;
  const uint64_t tiles_y = (uint64_t(properties.maxFramebufferHeight) + kTileSize - 1) / kTileSize;
  buffer_size_ = std::min({(tiles_x * tiles_y + kHeaderWords) * sizeof(uint32_t),
                           uint64_t(properties.maxStorageBufferRange), kMaxBufferSize});
  if (!util::CreateDedicatedAllocationBuffer(device, buffer_size_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                             util::MemoryPurpose::kDeviceLocal, buffer_, memory_)) {
    Shutdown();
    return false;
  }

  VkDescriptorSetLayoutBinding bindings[2] = {
      {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
  VkDescriptorSetLayoutCreateInfo set_info = {};
  set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_info.bindingCount = 2;
  set_info.pBindings = bindings;
  if (dfn.vkCreateDescriptorSetLayout(vk_device, &set_info, nullptr, &set_layout_) != VK_SUCCESS) {
    Shutdown();
    return false;
  }
  VkDescriptorPoolSize pool_sizes[2] = {
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxSources},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSources}};
  VkDescriptorPoolCreateInfo pool_info = {};
  pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_info.maxSets = kMaxSources;
  pool_info.poolSizeCount = 2;
  pool_info.pPoolSizes = pool_sizes;
  if (dfn.vkCreateDescriptorPool(vk_device, &pool_info, nullptr, &pool_) != VK_SUCCESS) {
    Shutdown();
    return false;
  }
  VkPushConstantRange push_constants = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t) * 3};
  VkPipelineLayoutCreateInfo layout_info = {};
  layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &set_layout_;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push_constants;
  if (dfn.vkCreatePipelineLayout(vk_device, &layout_info, nullptr, &layout_) != VK_SUCCESS) {
    Shutdown();
    return false;
  }
  std::vector<uint32_t> spirv;
  std::string error;
  if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, kBoundsShader, spirv, error,
                                  VK_API_VERSION_1_1)) {
    REXGPU_WARN("Native renderer: depth bounds shader unavailable: {}", error);
    Shutdown();
    return false;
  }
  pipeline_ = util::CreateComputePipeline(device, layout_, spirv.data(),
                                          spirv.size() * sizeof(uint32_t));
  if (pipeline_ == VK_NULL_HANDLE) {
    Shutdown();
    return false;
  }
  return true;
}

void DepthBounds::Shutdown() {
  if (!submitter_) {
    return;
  }
  const auto* device = submitter_->vulkan_device();
  const auto& dfn = device->functions();
  VkDevice vk_device = device->device();
  util::DestroyAndNullHandle(dfn.vkDestroyPipeline, vk_device, pipeline_);
  util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, vk_device, layout_);
  util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, vk_device, pool_);
  util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, vk_device, set_layout_);
  for (auto& [id, source] : sources_) {
    util::DestroyAndNullHandle(dfn.vkDestroyImageView, vk_device, source.view);
  }
  util::DestroyAndNullHandle(dfn.vkDestroyBuffer, vk_device, buffer_);
  util::DestroyAndNullHandle(dfn.vkFreeMemory, vk_device, memory_);
  sources_.clear();
  cached_target_ = 0;
  cached_version_ = 0;
  cached_lower_bound_version_ = 0;
  cached_frame_ = 0;
  cached_extent_ = {};
  builds_ = 0;
  monotone_reuses_ = 0;
  buffer_size_ = 0;
  submitter_ = nullptr;
}

const DepthBounds::Source* DepthBounds::GetSource(RenderTarget& target) {
  if (auto found = sources_.find(target.id); found != sources_.end()) {
    return found->second.set != VK_NULL_HANDLE ? &found->second : nullptr;
  }
  if (sources_.size() >= kMaxSources) {
    return nullptr;
  }
  const auto* device = submitter_->vulkan_device();
  const auto& dfn = device->functions();
  VkDevice vk_device = device->device();
  Source& source = sources_[target.id];
  VkImageViewCreateInfo view_info = {};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = target.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = target.vk_format;
  view_info.subresourceRange = util::InitializeSubresourceRange(VK_IMAGE_ASPECT_DEPTH_BIT);
  if (dfn.vkCreateImageView(vk_device, &view_info, nullptr, &source.view) != VK_SUCCESS) {
    return nullptr;
  }
  VkDescriptorSetAllocateInfo alloc_info = {};
  alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  alloc_info.descriptorPool = pool_;
  alloc_info.descriptorSetCount = 1;
  alloc_info.pSetLayouts = &set_layout_;
  if (dfn.vkAllocateDescriptorSets(vk_device, &alloc_info, &source.set) != VK_SUCCESS) {
    return nullptr;
  }
  VkDescriptorImageInfo image = {VK_NULL_HANDLE, source.view,
                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
  VkDescriptorBufferInfo buffer = {buffer_, 0, buffer_size_};
  VkWriteDescriptorSet writes[2] = {};
  for (uint32_t i = 0; i < 2; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = source.set;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
  }
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  writes[0].pImageInfo = &image;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  writes[1].pBufferInfo = &buffer;
  dfn.vkUpdateDescriptorSets(vk_device, 2, writes, 0, nullptr);
  return &source;
}

bool DepthBounds::Prepare(RenderTargets& targets, RenderTarget& source, VkExtent2D extent,
                         uint64_t frame, bool allow_monotone_reuse) {
  if (!submitter_ || !source.depth || source.samples != VK_SAMPLE_COUNT_1_BIT ||
      source.vk_format != VK_FORMAT_D32_SFLOAT_S8_UINT || !extent.width || !extent.height ||
      extent.width > source.host_width || extent.height > source.host_height) {
    return false;
  }
  if (cached_target_ == source.id &&
      extent.width <= cached_extent_.width && extent.height <= cached_extent_.height) {
    if (cached_version_ == source.depth_version) {
      return true;
    }
    // Every intervening depth write was depth-tested Greater/GreaterEqual.
    // The old minima may be smaller, but can never reject a visible sample.
    // Refresh across frames so a long-lived surface does not keep stale bounds.
    if (allow_monotone_reuse && cached_frame_ == frame &&
        cached_lower_bound_version_ == source.depth_lower_bound_version) {
      ++monotone_reuses_;
      return true;
    }
  }
  const uint32_t pitch = (extent.width + kTileSize - 1) / kTileSize;
  const uint32_t rows = (extent.height + kTileSize - 1) / kTileSize;
  if ((uint64_t(pitch) * rows + kHeaderWords) * sizeof(uint32_t) > buffer_size_) {
    return false;
  }
  const Source* set = GetSource(source);
  if (!set) {
    return false;
  }
  CommandRecorder* command_buffer = submitter_->OpenOutsideRenderPass(
      RenderPassEnd::kTargetLayout, GpuKind::kDepthBounds);
  if (!command_buffer) {
    return false;
  }
  VkBufferMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = buffer_;
  barrier.size = VK_WHOLE_SIZE;
  command_buffer->CmdVkPipelineBarrier(
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
  targets.Transition(command_buffer, source, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
  command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1,
                                         &set->set, 0, nullptr);
  uint32_t constants[3] = {extent.width, extent.height, pitch};
  command_buffer->CmdVkPushConstants(layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(constants), constants);
  command_buffer->CmdVkDispatch(pitch, rows, 1);
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
  targets.Transition(command_buffer, source, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
  cached_target_ = source.id;
  cached_version_ = source.depth_version;
  cached_lower_bound_version_ = source.depth_lower_bound_version;
  cached_frame_ = frame;
  cached_extent_ = extent;
  ++builds_;
  return true;
}

}  // namespace rex::graphics::native
