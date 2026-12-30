/**
 * @file        rex/graphics/created_shader.h
 * @brief       A shader at the moment the title creates it, before any draw with it
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <span>

namespace rex::graphics {

// Registers Direct3D sets with a pixel shader, whatever is drawn.
struct CreatedPixelShaderRegisters {
  uint32_t sq_program_cntl;
  uint32_t sq_context_misc;
  uint32_t sq_interpolator_cntl;
};

struct CreatedShader {
  bool pixel;
  // Big-endian, before Direct3D writes a vertex declaration into it.
  std::span<const uint32_t> ucode;
  // Of a pixel shader, when its container has them.
  std::optional<CreatedPixelShaderRegisters> pixel_registers;
};

}  // namespace rex::graphics
