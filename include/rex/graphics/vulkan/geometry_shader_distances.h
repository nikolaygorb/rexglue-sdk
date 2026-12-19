/**
 * @file        rex/graphics/vulkan/geometry_shader_distances.h
 * @brief       Cull condition for the built-in geometry shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 * @license     BSD 3-Clause License
 */
#pragma once

#include <rex/graphics/pipeline/shader/spirv_builder.h>
#include <cstdint>

namespace rex::graphics {

// A primitive is culled if any one plane is negative at all input vertices.
template <typename IsNegative>
spv::Id BuildPrimitiveCullCondition(SpirvBuilder& builder, uint32_t first, uint32_t end,
                                    uint32_t vertex_count, IsNegative is_negative) {
  spv::Id type_bool = builder.makeBoolType();
  spv::Id condition = spv::NoResult;
  for (uint32_t i = first; i < end; ++i) {
    spv::Id plane = spv::NoResult;
    for (uint32_t j = 0; j < vertex_count; ++j) {
      spv::Id negative = is_negative(i, j);
      plane = plane == spv::NoResult
                  ? negative
                  : builder.createBinOp(spv::OpLogicalAnd, type_bool, plane, negative);
    }
    if (plane != spv::NoResult) {
      condition = condition == spv::NoResult
                      ? plane
                      : builder.createBinOp(spv::OpLogicalOr, type_bool, condition, plane);
    }
  }
  return condition;
}

}  // namespace rex::graphics
