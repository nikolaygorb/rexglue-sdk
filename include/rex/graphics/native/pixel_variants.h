/**
 * @file        graphics/native/pixel_variants.h
 * @brief       Native renderer: the variants of a pixel shader not drawn with yet
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/created_shader.h>
#include <rex/graphics/native/pipelines.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>

namespace rex::graphics::native {

// A pixel shader is translated for the interpolators it takes, which its
// container tells, and for what is drawn around it: the attachments, the way
// depth is written. A title draws with few combinations of the latter, the same
// ones for shaders alike, so the known shaders tell them for a new one.
class PixelVariants {
 public:
  using Modification = SpirvShaderTranslator::Modification;

  // What a variant takes from the draws and not from the shader.
  struct Surroundings {
    // Modification without what comes from the shader.
    uint64_t modification;
    Pipelines::RenderPassKey render_pass;
  };

  // Of the shaders first drawn in a level, nine in ten or more need one of
  // these. More of them cover little: made in vain, they only delay the others.
  static constexpr size_t kMaxPerShader = 2;

  // A variant drawn with, now or in earlier runs.
  void Add(uint64_t shader_hash, uint64_t modification,
           const Pipelines::RenderPassKey& render_pass);
  void Clear();
  // Whether a variant of the shader was added.
  bool IsKnown(uint64_t shader_hash) const { return shaders_.contains(shader_hash); }

  // The likely ones for a shader writing these render targets (bits) that may
  // or may not have early depth tests; the most frequent first.
  std::vector<Surroundings> Get(uint32_t color_targets, bool early_z) const;

  // The whole modification of a shader (analyzed) in the surroundings.
  static uint64_t GetModification(const Surroundings& surroundings, const Shader& shader,
                                  const CreatedPixelShaderRegisters& registers);

 private:
  struct KnownShader {
    uint32_t color_targets = 0;
    bool early_z = false;
    // Indices in surroundings_.
    std::vector<uint32_t> surroundings;
  };
  std::unordered_map<uint64_t, KnownShader> shaders_;
  std::vector<Surroundings> surroundings_;
};

}  // namespace rex::graphics::native
