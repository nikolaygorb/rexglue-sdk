/**
 * @file        rex/graphics/vulkan/extended_dynamic_state.h
 * @brief       Draw state set with commands instead of being a part of pipelines
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <cstring>

namespace rex::graphics::vulkan {

// VK_EXT_extended_dynamic_state and VK_EXT_extended_dynamic_state2 as in
// Vulkan 1.3, the Vulkan enumerations as bytes.
struct ExtendedDynamicState {
  // VkPrimitiveTopology, of the class the pipeline was created with.
  uint8_t topology;
  uint8_t primitive_restart;
  // VkCullModeFlags, VkFrontFace.
  uint8_t cull_mode;
  uint8_t front_face;
  uint8_t depth_bias;
  uint8_t depth_test;
  uint8_t depth_write;
  // VkCompareOp.
  uint8_t depth_compare;
  uint8_t stencil_test;
  // VkStencilOp fail, pass, depth fail, then the VkCompareOp.
  uint8_t stencil_front[4];
  uint8_t stencil_back[4];

  // What one command sets.
  enum Part : uint32_t {
    kTopology = 1 << 0,
    kPrimitiveRestart = 1 << 1,
    kCullMode = 1 << 2,
    kFrontFace = 1 << 3,
    kDepthBias = 1 << 4,
    kDepthTest = 1 << 5,
    kDepthWrite = 1 << 6,
    kDepthCompare = 1 << 7,
    kStencilTest = 1 << 8,
    kStencilOps = 1 << 9,
    kAllParts = (1 << 10) - 1,
  };

  // The parts in which this differs from what is set.
  uint32_t GetChangedParts(const ExtendedDynamicState& set) const {
    uint32_t parts = 0;
    parts |= topology != set.topology ? kTopology : 0;
    parts |= primitive_restart != set.primitive_restart ? kPrimitiveRestart : 0;
    parts |= cull_mode != set.cull_mode ? kCullMode : 0;
    parts |= front_face != set.front_face ? kFrontFace : 0;
    parts |= depth_bias != set.depth_bias ? kDepthBias : 0;
    parts |= depth_test != set.depth_test ? kDepthTest : 0;
    parts |= depth_write != set.depth_write ? kDepthWrite : 0;
    parts |= depth_compare != set.depth_compare ? kDepthCompare : 0;
    parts |= stencil_test != set.stencil_test ? kStencilTest : 0;
    parts |= std::memcmp(stencil_front, set.stencil_front, sizeof(stencil_front)) ||
                     std::memcmp(stencil_back, set.stencil_back, sizeof(stencil_back))
                 ? kStencilOps
                 : 0;
    return parts;
  }
};

}  // namespace rex::graphics::vulkan
