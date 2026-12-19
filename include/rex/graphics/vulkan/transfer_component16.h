/**
 * @file        rex/graphics/vulkan/transfer_component16.h
 * @brief       Unpacking of 16-bit render target transfer components.
 *
 * @copyright   Copyright 2022 Ben Vanik. All rights reserved.
 * @modified    Rien Gupta, 2026 - Split out of the Vulkan render target cache
 * @license     BSD 3-Clause License
 */
#pragma once

#include <SPIRV/GLSL.std.450.h>
#include <rex/graphics/pipeline/shader/spirv_builder.h>

namespace rex::graphics {

inline spv::Id UnpackTransferDest16Component(SpirvBuilder& builder, spv::Id glsl,
                                             spv::Id packed_word, uint32_t component_index,
                                             bool dest_is_uint, bool dest_is_float16) {
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id width = builder.makeUintConstant(16);
  spv::Id offset = component_index & 1 ? width : builder.makeUintConstant(0);
  if (dest_is_uint) {
    return builder.createTriOp(spv::OpBitFieldUExtract, type_uint, packed_word, offset, width);
  }
  if (dest_is_float16) {
    spv::Id pair = builder.createUnaryBuiltinCall(
        builder.makeVectorType(type_float, 2), glsl, GLSLstd450UnpackHalf2x16, packed_word);
    return builder.createCompositeExtract(pair, type_float, component_index & 1);
  }
  // OpBitFieldSExtract requires the base and result to have the same type.
  spv::Id snorm = builder.createTriOp(spv::OpBitFieldSExtract, type_int,
                                     builder.createUnaryOp(spv::OpBitcast, type_int, packed_word),
                                     offset, width);
  spv::Id value = builder.createBinOp(
      spv::OpFMul, type_float, builder.createUnaryOp(spv::OpConvertSToF, type_float, snorm),
      builder.makeFloatConstant(1.0f / 32767.0f));
  return builder.createTriBuiltinCall(type_float, glsl, GLSLstd450NClamp, value,
                                       builder.makeFloatConstant(-1.0f),
                                       builder.makeFloatConstant(1.0f));
}

}  // namespace rex::graphics
