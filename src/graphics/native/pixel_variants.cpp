/**
 * @file        graphics/native/pixel_variants.cpp
 * @brief       Native renderer: the variants of a pixel shader not drawn with yet
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/native/pixel_variants.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace rex::graphics::native {

namespace {

using DepthStencilMode = SpirvShaderTranslator::Modification::DepthStencilMode;

// Without what GetModification sets, and without what is only known at a draw
// and never stored.
uint64_t WithoutShaderInputs(uint64_t modification) {
  SpirvShaderTranslator::Modification result(modification);
  result.pixel.interpolator_mask = 0;
  result.pixel.interpolators_centroid = 0;
  result.pixel.dynamic_addressable_register_count = 0;
  result.pixel.param_gen_enable = 0;
  result.pixel.param_gen_interpolator = 0;
  result.pixel.param_gen_point = 0;
  result.pixel.texture_signs_unsigned = 0;
  result.pixel.texture_exponents_zero = 0;
  return result.value;
}

}  // namespace

void PixelVariants::Add(uint64_t shader_hash, uint64_t modification,
                        const Pipelines::RenderPassKey& render_pass) {
  const uint64_t rest = WithoutShaderInputs(modification);
  auto known = std::find_if(
      surroundings_.begin(), surroundings_.end(), [&](const Surroundings& surroundings) {
        return surroundings.modification == rest &&
               !std::memcmp(&surroundings.render_pass, &render_pass, sizeof(render_pass));
      });
  const uint32_t index = uint32_t(known - surroundings_.begin());
  if (known == surroundings_.end()) {
    surroundings_.push_back({rest, render_pass});
  }
  KnownShader& shader = shaders_[shader_hash];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    shader.color_targets |= uint32_t(render_pass.color[i] != VK_FORMAT_UNDEFINED) << i;
  }
  shader.early_z |= Modification(rest).pixel.depth_stencil_mode == DepthStencilMode::kEarlyHint;
  if (std::find(shader.surroundings.begin(), shader.surroundings.end(), index) ==
      shader.surroundings.end()) {
    shader.surroundings.push_back(index);
  }
}

void PixelVariants::Clear() {
  shaders_.clear();
  surroundings_.clear();
}

std::vector<PixelVariants::Surroundings> PixelVariants::Get(uint32_t color_targets,
                                                            bool early_z) const {
  // Shaders drawn with each, index.
  std::vector<std::pair<uint32_t, uint32_t>> counts(surroundings_.size());
  for (uint32_t i = 0; i < counts.size(); ++i) {
    counts[i].second = i;
  }
  for (const auto& [hash, shader] : shaders_) {
    if (shader.color_targets == color_targets && shader.early_z == early_z) {
      for (uint32_t index : shader.surroundings) {
        ++counts[index].first;
      }
    }
  }
  std::erase_if(counts, [](const auto& count) { return !count.first; });
  std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second < b.second;
  });
  if (counts.size() > kMaxPerShader) {
    counts.resize(kMaxPerShader);
  }
  std::vector<Surroundings> result;
  for (const auto& [count, index] : counts) {
    result.push_back(surroundings_[index]);
  }
  return result;
}

uint64_t PixelVariants::GetModification(const Surroundings& surroundings, const Shader& shader,
                                        const CreatedPixelShaderRegisters& registers) {
  reg::SQ_PROGRAM_CNTL program_cntl;
  program_cntl.value = registers.sq_program_cntl;
  reg::SQ_CONTEXT_MISC context_misc;
  context_misc.value = registers.sq_context_misc;
  reg::SQ_INTERPOLATOR_CNTL interpolator_cntl;
  interpolator_cntl.value = registers.sq_interpolator_cntl;
  Modification modification(surroundings.modification);
  uint32_t param_gen_pos;
  // Direct3D enables the interpolators the shader declares; its vertex shader
  // writes them.
  modification.pixel.interpolator_mask =
      shader.GetInterpolatorInputMask(program_cntl, context_misc, param_gen_pos) &
      interpolator_cntl.param_shade;
  if (param_gen_pos < xenos::kMaxInterpolators) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = param_gen_pos;
  }
  modification.pixel.dynamic_addressable_register_count =
      shader.GetDynamicAddressableRegisterCount(program_cntl.ps_num_reg);
  return modification.value;
}

}  // namespace rex::graphics::native
