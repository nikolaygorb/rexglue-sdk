/**
 * @file        graphics/native/pipeline_storage_policy.h
 * @brief       Native renderer: which stored pipelines this run creates, and file names
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <string>

#include <fmt/format.h>

#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::native {

// The settings a pixel shader modification depends on. Descriptions stored
// under other ones stay in the file (the player may switch back) but aren't
// created: no draw of this run can ask for them.
struct StoredPipelineSettings {
  // !spirv_pixel_shader_no_contraction.
  bool contraction_allowed = false;
  // depth_float24_convert_in_pixel_shader, where the device can.
  bool depth_float24_convert = false;
  // depth_float24_round.
  bool depth_float24_round = false;
};

inline bool IsStoredPipelineCurrent(uint64_t pixel_shader_hash, uint64_t pixel_shader_modification,
                                    const StoredPipelineSettings& settings) {
  if (!pixel_shader_hash) {
    // The host's depth-only float24 shader: 0 none, 1 truncating, 2 rounding.
    return !pixel_shader_modification ||
           (settings.depth_float24_convert &&
            pixel_shader_modification == (settings.depth_float24_round ? 2u : 1u));
  }
  using Modification = SpirvShaderTranslator::Modification;
  const Modification modification(pixel_shader_modification);
  if (bool(modification.pixel.contraction_allowed) != settings.contraction_allowed) {
    return false;
  }
  switch (modification.pixel.depth_stencil_mode) {
    case Modification::DepthStencilMode::kFloat24Truncating:
    case Modification::DepthStencilMode::kFloat24TruncatingPolygonOffset:
      return settings.depth_float24_convert && !settings.depth_float24_round;
    case Modification::DepthStencilMode::kFloat24Rounding:
    case Modification::DepthStencilMode::kFloat24RoundingPolygonOffset:
      return settings.depth_float24_convert && settings.depth_float24_round;
    default:
      return true;
  }
}

// The depth formats this device draws the guest's D24S8 and D24FS8 with. A
// description made on another GPU may have a format this one hasn't: the guest
// format it stands for is drawn with the other one here.
inline VkFormat StoredDepthFormatHere(VkFormat stored, VkFormat unorm24, VkFormat float24) {
  if (stored == VK_FORMAT_UNDEFINED || stored == unorm24 || stored == float24) {
    return stored;
  }
  return stored == VK_FORMAT_D24_UNORM_S8_UINT ? unorm24 : float24;
}

// The driver's cache of one title on one GPU model. The driver's version isn't
// in the name: its header tells it, and the file is then written over.
inline std::string DriverCacheFileName(uint32_t title_id, uint32_t vendor_id, uint32_t device_id) {
  return fmt::format("{:08X}.native.{:04x}_{:04x}.vk.bin", title_id, vendor_id, device_id);
}

// Before there was one a GPU.
inline std::string OldDriverCacheFileName(uint32_t title_id) {
  return fmt::format("{:08X}.native.vk.bin", title_id);
}

}  // namespace rex::graphics::native
