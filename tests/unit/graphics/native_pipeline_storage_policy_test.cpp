/**
 * @file        graphics/native_pipeline_storage_policy_test.cpp
 * @brief       Native renderer: which stored pipelines a run creates, and what is kept across
 *              SDK versions
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/pipeline_storage_policy.h>

using namespace rex::graphics;
using namespace rex::graphics::native;
using Modification = SpirvShaderTranslator::Modification;
using DepthStencilMode = Modification::DepthStencilMode;

namespace {

uint64_t Pixel(DepthStencilMode mode, bool contraction_allowed = false) {
  Modification modification;
  modification.pixel.depth_stencil_mode = mode;
  modification.pixel.contraction_allowed = contraction_allowed;
  return modification.value;
}

}  // namespace

TEST_CASE("Stored pipelines of the current settings are created", "[graphics][native_storage]") {
  const StoredPipelineSettings settings;
  CHECK(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kNoModifiers), settings));
  CHECK(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kEarlyHint), settings));
  CHECK(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kPolygonOffset), settings));
  // Depth only.
  CHECK(IsStoredPipelineCurrent(0, 0, settings));
}

TEST_CASE("Stored pipelines of other settings are left out", "[graphics][native_storage]") {
  StoredPipelineSettings settings;
  const uint64_t truncating = Pixel(DepthStencilMode::kFloat24Truncating);
  const uint64_t rounding = Pixel(DepthStencilMode::kFloat24RoundingPolygonOffset);

  CHECK_FALSE(IsStoredPipelineCurrent(1, truncating, settings));
  CHECK_FALSE(IsStoredPipelineCurrent(1, rounding, settings));
  CHECK_FALSE(IsStoredPipelineCurrent(0, 1, settings));
  CHECK_FALSE(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kEarlyHint, true), settings));

  settings.depth_float24_convert = true;
  CHECK(IsStoredPipelineCurrent(1, truncating, settings));
  CHECK_FALSE(IsStoredPipelineCurrent(1, rounding, settings));
  CHECK(IsStoredPipelineCurrent(0, 1, settings));
  CHECK_FALSE(IsStoredPipelineCurrent(0, 2, settings));
  // Draws to a D24S8 target don't convert, whatever the setting.
  CHECK(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kEarlyHint), settings));

  settings.depth_float24_round = true;
  CHECK_FALSE(IsStoredPipelineCurrent(1, truncating, settings));
  CHECK(IsStoredPipelineCurrent(1, rounding, settings));
  CHECK(IsStoredPipelineCurrent(0, 2, settings));

  settings.contraction_allowed = true;
  CHECK(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kEarlyHint, true), settings));
  CHECK_FALSE(IsStoredPipelineCurrent(1, Pixel(DepthStencilMode::kEarlyHint), settings));
}

TEST_CASE("Stored depth formats follow the device", "[graphics][native_storage]") {
  constexpr VkFormat kD24 = VK_FORMAT_D24_UNORM_S8_UINT;
  constexpr VkFormat kD32 = VK_FORMAT_D32_SFLOAT_S8_UINT;
  // Both supported: as stored.
  CHECK(StoredDepthFormatHere(kD24, kD24, kD32) == kD24);
  CHECK(StoredDepthFormatHere(kD32, kD24, kD32) == kD32);
  // No D24S8 attachments.
  CHECK(StoredDepthFormatHere(kD24, kD32, kD32) == kD32);
  CHECK(StoredDepthFormatHere(kD32, kD32, kD32) == kD32);
  // No D32S8 ones.
  CHECK(StoredDepthFormatHere(kD32, kD24, kD24) == kD24);
  // No depth attachment.
  CHECK(StoredDepthFormatHere(VK_FORMAT_UNDEFINED, kD32, kD32) == VK_FORMAT_UNDEFINED);
}

TEST_CASE("Driver cache files are named by GPU", "[graphics][native_storage]") {
  CHECK(DriverCacheFileName(0x4D5307E6, 0x10DE, 0x2704) == "4D5307E6.native.10de_2704.vk.bin");
  CHECK(DriverCacheFileName(0x4D5307E6, 0x8086, 0xA780) == "4D5307E6.native.8086_a780.vk.bin");
  CHECK(OldDriverCacheFileName(0x4D5307E6) == "4D5307E6.native.vk.bin");
}

// Every bit of the modifications stored on players' disks. When this fails, the
// stored descriptions mean something else: change Modification::kVersion, empty
// kSameLayoutVersions, and correct the values here.
TEST_CASE("Layout of the stored shader modifications", "[graphics][native_storage]") {
  CHECK(Modification::kVersion == 0x20261221);

#define CHECK_FIELD(stage, field, all_ones, expected)                        \
  do {                                                                       \
    Modification modification;                                               \
    modification.stage.field = decltype(modification.stage.field)(all_ones); \
    CHECK(modification.value == uint64_t(expected));                         \
  } while (false)

  CHECK_FIELD(vertex, interpolator_mask, 0xFFFF, 0xFFFFull);
  CHECK_FIELD(vertex, output_point_parameters, 1, 1ull << 16);
  CHECK_FIELD(vertex, dynamic_addressable_register_count, 0xFF, 0xFFull << 17);
  CHECK_FIELD(vertex, user_clip_plane_count, 7, 7ull << 25);
  CHECK_FIELD(vertex, user_clip_plane_cull, 1, 1ull << 28);
  CHECK_FIELD(vertex, vertex_kill_and, 1, 1ull << 29);
  CHECK_FIELD(vertex, point_ps_ucp_mode, 3, 3ull << 30);
  CHECK_FIELD(vertex, host_vertex_shader_type, 1, 1ull << 32);
  CHECK_FIELD(vertex, tessellation_mode, 3, 3ull << (32 + Shader::kHostVertexShaderTypeBitCount));

  CHECK_FIELD(pixel, interpolator_mask, 0xFFFF, 0xFFFFull);
  CHECK_FIELD(pixel, interpolators_centroid, 0xFFFF, 0xFFFFull << 16);
  CHECK_FIELD(pixel, dynamic_addressable_register_count, 0xFF, 0xFFull << 32);
  CHECK_FIELD(pixel, param_gen_enable, 1, 1ull << 40);
  CHECK_FIELD(pixel, param_gen_interpolator, 0xF, 0xFull << 41);
  CHECK_FIELD(pixel, param_gen_point, 1, 1ull << 45);
  CHECK_FIELD(pixel, depth_stencil_mode, 7, 7ull << 46);
  CHECK_FIELD(pixel, contraction_allowed, 1, 1ull << 49);
  CHECK_FIELD(pixel, rt0_blend_rgb_factor_for_premult, 0x1F, 0x1Full << 50);
  CHECK_FIELD(pixel, rt0_blend_a_factor_for_premult, 0x1F, 0x1Full << 55);
  CHECK_FIELD(pixel, resolution_scale_native, 1, 1ull << 60);
  CHECK_FIELD(pixel, zpd_total, 1, 1ull << 61);
  CHECK_FIELD(pixel, texture_signs_unsigned, 1, 1ull << 62);
  CHECK_FIELD(pixel, texture_exponents_zero, 1, 1ull << 63);
#undef CHECK_FIELD

  // The enumerations stored in them.
  CHECK(uint32_t(DepthStencilMode::kEarlyHint) == 1);
  CHECK(uint32_t(DepthStencilMode::kFloat24Truncating) == 2);
  CHECK(uint32_t(DepthStencilMode::kFloat24Rounding) == 3);
  CHECK(uint32_t(DepthStencilMode::kPolygonOffset) == 4);
  CHECK(uint32_t(DepthStencilMode::kFloat24TruncatingPolygonOffset) == 5);
  CHECK(uint32_t(DepthStencilMode::kFloat24RoundingPolygonOffset) == 6);
}
