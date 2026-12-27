/**
 * @file        graphics/texture_fetch_constant_test.cpp
 * @brief       Tests for texture fetch constant fields read by the shader translators
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/texture/point_fetch.h>
#include <rex/graphics/xenos.h>

using namespace rex::graphics;

// xenia-canary 8486e97a0. The DXBC and SPIR-V translators read MipMinLevel and
// MipMaxLevel from word 4 with hardcoded bit offsets (2:5 and 6:9).
TEST_CASE("Texture fetch constant mip levels are at word 4 bits 2:5 and 6:9",
          "[graphics][texture]") {
  xenos::xe_gpu_texture_fetch_t fetch = {};
  fetch.mip_min_level = 0b1011;
  fetch.mip_max_level = 0b0110;
  CHECK(((fetch.dword_4 >> 2) & 0xF) == 0b1011);
  CHECK(((fetch.dword_4 >> 6) & 0xF) == 0b0110);
  CHECK((fetch.dword_4 & ~(UINT32_C(0xFF) << 2)) == 0);
}

// The per-axis gradient exponent biases (LodBiasH/V) are signed 5-bit fields of word 4
// at bits 22 and 27. The translators ignore them (rexglue f6b83f45, edge f5206d804).
TEST_CASE("Texture fetch constant gradient exponent biases are at word 4 bits 22 and 27",
          "[graphics][texture]") {
  xenos::xe_gpu_texture_fetch_t fetch = {};
  fetch.grad_exp_adjust_h = -16;
  fetch.grad_exp_adjust_v = 15;
  CHECK(int32_t(fetch.dword_4 << 5) >> 27 == -16);
  CHECK(int32_t(fetch.dword_4) >> 27 == 15);
}

// xenia-canary 9e9d3cdd3. Vertex fetch bounds use the address (dwords, bits 2:31 of
// word 0) and the size (words, bits 2:25 of word 1); the end in bytes is
// (word_0 & ~3) + size * 4.
TEST_CASE("Vertex fetch constant end is base plus size", "[graphics][fetch]") {
  xenos::xe_gpu_vertex_fetch_t fetch = {};
  fetch.type = xenos::FetchConstantType::kVertex;
  fetch.address = 0x1234567;
  fetch.endian = xenos::Endian::k8in32;
  fetch.size = 0xABCDEF;
  CHECK((fetch.dword_0 >> 2) == 0x1234567);
  CHECK(((fetch.dword_1 >> 2) & ((UINT32_C(1) << 24) - 1)) == 0xABCDEF);
  CHECK((fetch.dword_0 & ~UINT32_C(3)) + ((fetch.dword_1 >> 2) & 0xFFFFFF) * 4 ==
        (UINT32_C(0x1234567) + UINT32_C(0xABCDEF)) * 4);
}

// edge 297b4e531: whether a fetch with point filters of its own returns a single
// texel depends on the filters it leaves to the fetch constant.
TEST_CASE("Fetch constant filters that don't blend are flagged for scaled integers only",
          "[graphics][texture]") {
  using texture_util::GetUnblendedScaleBits;
  using texture_util::kScaleBitsNoAnisotropy;
  using texture_util::kScaleBitsNoMipBlend;
  constexpr uint32_t kWidth8 = 7;
  xenos::xe_gpu_texture_fetch_t fetch = {};
  fetch.num_format = 1;
  fetch.mag_filter = xenos::TextureFilter::kLinear;
  fetch.min_filter = xenos::TextureFilter::kLinear;
  fetch.mip_filter = xenos::TextureFilter::kLinear;
  fetch.aniso_filter = xenos::AnisoFilter::kDisabled;
  fetch.mip_max_level = 3;
  CHECK(GetUnblendedScaleBits(fetch, kWidth8) == kScaleBitsNoAnisotropy);
  // A single level has nothing to blend with.
  fetch.mip_min_level = 3;
  CHECK(GetUnblendedScaleBits(fetch, kWidth8) == (kScaleBitsNoAnisotropy | kScaleBitsNoMipBlend));
  fetch.mip_min_level = 0;
  for (xenos::TextureFilter filter :
       {xenos::TextureFilter::kPoint, xenos::TextureFilter::kBaseMap}) {
    fetch.mip_filter = filter;
    CHECK(GetUnblendedScaleBits(fetch, kWidth8) == (kScaleBitsNoAnisotropy | kScaleBitsNoMipBlend));
  }
  // Anisotropic filtering is linear on the host, whatever the other filters.
  fetch.aniso_filter = xenos::AnisoFilter::kMax_4_1;
  CHECK(GetUnblendedScaleBits(fetch, kWidth8) == kScaleBitsNoMipBlend);

  // Nothing is scaled to an integer: no bits, the slot stays specializable.
  fetch.aniso_filter = xenos::AnisoFilter::kDisabled;
  CHECK(GetUnblendedScaleBits(fetch, UINT32_C(1) << 26) == 0);
  fetch.num_format = 0;
  CHECK(GetUnblendedScaleBits(fetch, kWidth8 | (UINT32_C(1) << 24)) == 0);
}

TEST_CASE("A fetch instruction with point filters names the constant's filters it needs",
          "[graphics][texture]") {
  using texture_util::kScaleBitsNoAnisotropy;
  using texture_util::kScaleBitsNoMipBlend;
  ParsedTextureFetchInstruction instr;
  instr.opcode = ucode::FetchOpcode::kTextureFetch;
  instr.dimension = xenos::FetchOpDimension::k2D;
  // All filters from the fetch constant: bit 26 tells.
  CHECK_FALSE(instr.GetInstructionPointScaleBits(true));
  instr.attributes.mag_filter = xenos::TextureFilter::kPoint;
  CHECK_FALSE(instr.GetInstructionPointScaleBits(true));
  instr.attributes.min_filter = xenos::TextureFilter::kPoint;
  CHECK(instr.GetInstructionPointScaleBits(true) ==
        (kScaleBitsNoAnisotropy | kScaleBitsNoMipBlend));
  instr.attributes.mip_filter = xenos::TextureFilter::kPoint;
  CHECK(instr.GetInstructionPointScaleBits(true) == kScaleBitsNoAnisotropy);
  instr.attributes.aniso_filter = xenos::AnisoFilter::kDisabled;
  CHECK(instr.GetInstructionPointScaleBits(true) == 0u);
  instr.attributes.mip_filter = xenos::TextureFilter::kLinear;
  CHECK_FALSE(instr.GetInstructionPointScaleBits(true));
  instr.attributes.mip_filter = xenos::TextureFilter::kPoint;
  instr.attributes.aniso_filter = xenos::AnisoFilter::kMax_2_1;
  CHECK_FALSE(instr.GetInstructionPointScaleBits(true));
  // The sampler is anisotropic with a computed LOD only.
  CHECK(instr.GetInstructionPointScaleBits(false) == 0u);
  instr.attributes.aniso_filter = xenos::AnisoFilter::kUseFetchConst;
  CHECK(instr.GetInstructionPointScaleBits(false) == 0u);
  instr.attributes.aniso_filter = xenos::AnisoFilter::kDisabled;
  instr.dimension = xenos::FetchOpDimension::k3DOrStacked;
  CHECK_FALSE(instr.GetInstructionPointScaleBits(true));
}
