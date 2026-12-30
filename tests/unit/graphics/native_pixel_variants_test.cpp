/**
 * @file        graphics/native_pixel_variants_test.cpp
 * @brief       The variants made ahead for a pixel shader not drawn with yet
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/pixel_variants.h>
#include <rex/graphics/format/ucode.h>
#include <rex/string/buffer.h>

using namespace rex::graphics;
using namespace rex::graphics::native;

namespace {

using Modification = PixelVariants::Modification;
using DepthStencilMode = Modification::DepthStencilMode;

Pipelines::RenderPassKey Pass(uint32_t targets, VkSampleCountFlagBits samples) {
  Pipelines::RenderPassKey key;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (targets & (1u << i)) {
      key.color[i] = VK_FORMAT_R8G8B8A8_UNORM;
    }
  }
  key.depth = VK_FORMAT_D32_SFLOAT_S8_UINT;
  key.samples = samples;
  return key;
}

uint64_t Early(uint32_t interpolators) {
  Modification modification;
  modification.pixel.interpolator_mask = interpolators;
  modification.pixel.depth_stencil_mode = DepthStencilMode::kEarlyHint;
  return modification.value;
}

uint64_t Late(uint32_t interpolators) {
  Modification modification;
  modification.pixel.interpolator_mask = interpolators;
  return modification.value;
}

// One instruction, r[last_register] = max(r[last_register], r[last_register]).
struct TestShader : Shader {
  static std::array<uint32_t, 6> Code(uint32_t last_register) {
    return {1u | (1u << 12),
            uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
            0u,
            last_register | (0xFu << 16) | (uint32_t(ucode::AluScalarOpcode::kRetainPrev) << 26),
            0u,
            (last_register << 8) | (last_register << 16) |
                (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)};
  }
  explicit TestShader(uint32_t last_register) : TestShader(Code(last_register)) {}
  explicit TestShader(const std::array<uint32_t, 6>& code)
      : Shader(xenos::ShaderType::kPixel, 0, code.data(), code.size(), std::endian::native) {
    rex::string::StringBuffer disassembly;
    AnalyzeUcode(disassembly);
  }
};

}  // namespace

TEST_CASE("Pixel variants: the surroundings of shaders alike", "[graphics][native]") {
  PixelVariants variants;
  CHECK(variants.Get(1, true).empty());

  const auto msaa = Pass(1, VK_SAMPLE_COUNT_4_BIT), single = Pass(1, VK_SAMPLE_COUNT_1_BIT);
  variants.Add(1, Early(0x3), single);
  variants.Add(1, Early(0x3), msaa);
  variants.Add(2, Early(0x7), msaa);
  // The same again, with other interpolators, is the same surroundings.
  variants.Add(2, Early(0x1), msaa);
  // Another way to write depth, other targets.
  variants.Add(3, Late(0x3), single);
  variants.Add(4, Early(0x3), Pass(3, VK_SAMPLE_COUNT_1_BIT));
  CHECK(variants.IsKnown(4));
  CHECK_FALSE(variants.IsKnown(5));

  const auto early = variants.Get(1, true);
  REQUIRE(early.size() == 2);
  // The most frequent first.
  CHECK(early[0].render_pass.samples == VK_SAMPLE_COUNT_4_BIT);
  CHECK(early[1].render_pass.samples == VK_SAMPLE_COUNT_1_BIT);
  CHECK(early[0].modification == Early(0));
  const auto late = variants.Get(1, false);
  REQUIRE(late.size() == 1);
  CHECK(late[0].modification == Late(0));
  REQUIRE(variants.Get(3, true).size() == 1);
  CHECK(variants.Get(3, false).empty());

  variants.Clear();
  CHECK_FALSE(variants.IsKnown(1));
  CHECK(variants.Get(1, true).empty());
}

TEST_CASE("Pixel variants: no more than worth it", "[graphics][native]") {
  PixelVariants variants;
  for (uint32_t premultiply = 0; premultiply < 10; ++premultiply) {
    Modification modification(Early(1));
    modification.pixel.rt0_blend_rgb_factor_for_premult = xenos::BlendFactor(premultiply);
    variants.Add(1, modification.value, Pass(1, VK_SAMPLE_COUNT_1_BIT));
  }
  CHECK(variants.Get(1, true).size() == PixelVariants::kMaxPerShader);
}

TEST_CASE("Pixel variants: what is only known at a draw is left out", "[graphics][native]") {
  PixelVariants variants;
  Modification modification(Early(0x5));
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 3;
  modification.pixel.param_gen_point = 1;
  modification.pixel.interpolators_centroid = 0x5;
  modification.pixel.texture_signs_unsigned = 1;
  modification.pixel.texture_exponents_zero = 1;
  modification.pixel.contraction_allowed = 1;
  variants.Add(1, modification.value, Pass(1, VK_SAMPLE_COUNT_1_BIT));
  const auto surroundings = variants.Get(1, true);
  REQUIRE(surroundings.size() == 1);
  Modification expected(Early(0));
  expected.pixel.contraction_allowed = 1;
  CHECK(surroundings[0].modification == expected.value);
}

TEST_CASE("Pixel variants: the interpolators from the shader's registers", "[graphics][native]") {
  const PixelVariants::Surroundings surroundings = {Early(0), Pass(1, VK_SAMPLE_COUNT_1_BIT)};
  const TestShader shader(3);
  REQUIRE(shader.register_static_address_bound() == 4);

  // Those declared, of those the shader has registers for.
  CreatedPixelShaderRegisters registers = {0, 0, 0x5};
  CHECK(PixelVariants::GetModification(surroundings, shader, registers) == Early(0x5));
  registers.sq_interpolator_cntl = 0xFF;
  CHECK(PixelVariants::GetModification(surroundings, shader, registers) == Early(0xF));

  // The pixel position in interpolator 2 instead.
  reg::SQ_PROGRAM_CNTL program_cntl = {};
  program_cntl.param_gen = 1;
  reg::SQ_CONTEXT_MISC context_misc = {};
  context_misc.param_gen_pos = 2;
  registers.sq_program_cntl = program_cntl.value;
  registers.sq_context_misc = context_misc.value;
  Modification expected(Early(0xB));
  expected.pixel.param_gen_enable = 1;
  expected.pixel.param_gen_interpolator = 2;
  CHECK(PixelVariants::GetModification(surroundings, shader, registers) == expected.value);
}
