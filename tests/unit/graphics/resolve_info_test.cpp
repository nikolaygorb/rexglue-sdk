/**
 * @file        graphics/resolve_info_test.cpp
 * @brief       Tests for the resolve setup taken from the guest's registers
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <bit>
#include <cstring>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/system/xmemory.h>

#include "test_memory.h"
#include "shared_memory_test_utils.h"
#include "cpu_benchmark_utils.h"

// Defined with the GPU core (graphics/command_processor.cpp), which unit_tests doesn't compile;
// read by draw_util. Same default.
REXCVAR_DEFINE_BOOL(occlusion_query_viz, false, "GPU", "Test copy of the plugin cvar");

using namespace rex::graphics;

TEST_CASE("Xenos viewport calculation CPU benchmark", "[.af_cpu_benchmark]") {
  auto regs = std::make_unique<RegisterFile>();
  std::memset(regs->values, 0, sizeof(regs->values));
  (*regs)[XE_GPU_REG_PA_CL_VTE_CNTL] = 0x3F;
  (*regs)[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(640.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_YSCALE] = std::bit_cast<uint32_t>(-360.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(640.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_YOFFSET] = std::bit_cast<uint32_t>(360.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_ZSCALE] = std::bit_cast<uint32_t>(1.0f);
  reg::RB_DEPTHCONTROL depth{};
  depth.z_enable = 1;
  draw_util::ViewportCache cache;
  const int change_mode = GENERATE(0, 1, 2);
  CAPTURE(change_mode);
  auto update = [&]() {
    if (change_mode == 1) {
      (*regs)[XE_GPU_REG_PA_CL_VPORT_XOFFSET] ^= 0x10000;
    } else if (change_mode == 2) {
      auto& offset = (*regs)[XE_GPU_REG_PA_CL_VPORT_XOFFSET];
      offset = (offset & 0xFFFF0000) | ((offset + 1) & 0xFFFF);
    }
  };
  const std::string label = change_mode == 0 ? "Stable viewport" :
                            change_mode == 1 ? "Alternating viewport" : "Changing viewport";
  auto baseline = [&]() {
    update();
    draw_util::ViewportInfo info;
    draw_util::GetHostViewportInfo(*regs, 2, 2, false, 16384, 16384, false, depth, true, true,
                                   false, info);
    return info;
  };
  auto candidate = [&]() {
    update();
    draw_util::ViewportInfo info;
    cache.Get(*regs, 2, 2, false, 16384, 16384, false, depth, true, true, false, info);
    return info;
  };
  rex::testing::graphics::MeasureCpuPair(label, baseline, candidate);
}

TEST_CASE("Xenos viewport cache matches the uncached result across all draw inputs",
          "[graphics][draw][viewport]") {
  rex::testing::graphics::FlagOverride half_pixel("half_pixel_offset", true);
  rex::testing::graphics::FlagOverride host_pixel("draw_resolution_scaled_half_pixel_offset",
                                                false);
  auto regs = std::make_unique<RegisterFile>();
  std::memset(regs->values, 0, sizeof(regs->values));
  (*regs)[XE_GPU_REG_PA_CL_VTE_CNTL] = 0x3F;
  (*regs)[XE_GPU_REG_PA_CL_VPORT_XSCALE] = std::bit_cast<uint32_t>(640.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_YSCALE] = std::bit_cast<uint32_t>(-360.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_XOFFSET] = std::bit_cast<uint32_t>(640.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_YOFFSET] = std::bit_cast<uint32_t>(360.0f);
  (*regs)[XE_GPU_REG_PA_CL_VPORT_ZSCALE] = std::bit_cast<uint32_t>(1.0f);
  reg::RB_DEPTHCONTROL depth{};
  depth.z_enable = 1;

  draw_util::ViewportCache cache;
  uint32_t sx = 2, sy = 2, x_max = 16384, y_max = 16384;
  bool origin_bottom_left = true, reverse_z = false, convert_z = true, full_float24 = true;
  bool writes_depth = false, offset_in_edram = false, sample_positions = false;
  auto compare = [&](bool hit) {
    draw_util::ViewportInfo expected{}, actual{};
    draw_util::GetHostViewportInfo(*regs, sx, sy, origin_bottom_left, x_max, y_max, reverse_z,
                                   depth, convert_z, full_float24, writes_depth, expected,
                                   offset_in_edram, sample_positions);
    CHECK(cache.Get(*regs, sx, sy, origin_bottom_left, x_max, y_max, reverse_z, depth, convert_z,
                    full_float24, writes_depth, actual, offset_in_edram, sample_positions) == hit);
    CHECK(std::memcmp(&actual, &expected, sizeof(actual)) == 0);
  };
  compare(false);
  compare(true);

  SECTION("Float24 depth format changes even with the same depth control") {
    reg::RB_DEPTH_INFO info{};
    info.depth_format = xenos::DepthRenderTargetFormat::kD24FS8;
    (*regs)[XE_GPU_REG_RB_DEPTH_INFO] = info.value;
  }
  SECTION("MSAA sample positions") {
    reg::RB_SURFACE_INFO surface{};
    surface.msaa_samples = xenos::MsaaSamples::k4X;
    (*regs)[XE_GPU_REG_RB_SURFACE_INFO] = surface.value;
    compare(false);
    sample_positions = true;
  }
  SECTION("Viewport registers") {
    for (uint32_t i = 0; i < 6; ++i) {
      (*regs)[XE_GPU_REG_PA_CL_VPORT_XSCALE + i] = std::bit_cast<uint32_t>(1.25f + float(i));
      compare(false);
      compare(true);
    }
    (*regs)[XE_GPU_REG_PA_CL_VTE_CNTL] = 0;
  }
  SECTION("Draw resolution scale and host limits") {
    ++sx;
    compare(false);
    compare(true);
    ++sy;
    compare(false);
    compare(true);
    x_max /= 2;
    compare(false);
    compare(true);
    y_max /= 2;
  }
  SECTION("Live half-pixel settings") {
    REQUIRE(rex::cvar::SetFlagByName("draw_resolution_scaled_half_pixel_offset", "true"));
    compare(false);
    REQUIRE(rex::cvar::SetFlagByName("half_pixel_offset", "false"));
  }
  SECTION("All host depth and coordinate options") {
    origin_bottom_left = false;
    compare(false);
    compare(true);
    reverse_z = true;
    compare(false);
    compare(true);
    convert_z = false;
    compare(false);
    compare(true);
    full_float24 = false;
    compare(false);
    compare(true);
    writes_depth = true;
    compare(false);
    compare(true);
    offset_in_edram = true;
    compare(false);
    compare(true);
    depth.z_enable = 0;
  }
  SECTION("Two recently used states both hit") {
    ++sx;
    compare(false);
    --sx;
    compare(true);
    ++sx;
    compare(true);
    ++sy;
  }
  SECTION("Rapidly changing input bypasses the cache and eventually recovers") {
    auto& offset = (*regs)[XE_GPU_REG_PA_CL_VPORT_XOFFSET];
    for (uint32_t i = 0; i < 132; ++i) {
      ++offset;
      compare(false);
    }
    // Four misses are followed by 128 bypassed draws. The same key will be
    // stored on the next draw, then the cache hits again.
  }
  SECTION("Reset invalidates even the same key") { cache.Reset(); }
  compare(false);
  compare(true);
}

TEST_CASE("Only stencil operations that always pass and keep both faces are omitted",
          "[graphics][draw][stencil]") {
  auto regs = std::make_unique<RegisterFile>();
  reg::RB_MODECONTROL mode{};
  mode.edram_mode = xenos::EdramMode::kColorDepth;
  (*regs)[reg::RB_MODECONTROL::register_index] = mode.value;
  reg::RB_DEPTHCONTROL depth{};
  depth.stencil_enable = 1;
  depth.stencilfunc = xenos::CompareFunction::kAlways;
  depth.stencilfunc_bf = xenos::CompareFunction::kAlways;
  depth.z_enable = 1;
  depth.z_write_enable = 1;
  depth.zfunc = xenos::CompareFunction::kLess;

  SECTION("An enabled depth test and its writes are retained") {
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    auto normalized = draw_util::GetNormalizedDepthControl(*regs);
    CHECK_FALSE(normalized.stencil_enable);
    CHECK(normalized.z_enable);
    CHECK(normalized.z_write_enable);
    CHECK(normalized.zfunc == xenos::CompareFunction::kLess);
    // The native temporal scene contract preserves attachment identity.
    CHECK(draw_util::GetNormalizedDepthControl(*regs, false).value == depth.value);
  }
  SECTION("Both enabled faces are no-ops") {
    depth.backface_enable = 1;
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    CHECK_FALSE(draw_util::GetNormalizedDepthControl(*regs).stencil_enable);
  }
  SECTION("A test that can reject pixels remains enabled") {
    depth.stencilfunc = xenos::CompareFunction::kEqual;
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    CHECK(draw_util::GetNormalizedDepthControl(*regs).stencil_enable);
  }
  SECTION("A write on depth failure remains enabled") {
    depth.stencilzfail = xenos::StencilOp::kReplace;
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    CHECK(draw_util::GetNormalizedDepthControl(*regs).stencil_enable);
  }
  SECTION("An active back face writes stencil") {
    depth.backface_enable = 1;
    depth.stencilzpass_bf = xenos::StencilOp::kReplace;
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    CHECK(draw_util::GetNormalizedDepthControl(*regs).stencil_enable);
    depth.backface_enable = 0;
    (*regs)[reg::RB_DEPTHCONTROL::register_index] = depth.value;
    CHECK_FALSE(draw_util::GetNormalizedDepthControl(*regs).stencil_enable);
  }
}

namespace {

// A 1280x720 k_8_8_8_8 color resolve into a slice of a 3D texture whose slices are
// RB_COPY_SURFACE_SLICE / dest_pitch rows tall.
draw_util::ResolveInfo ResolveToVolume(uint32_t surface_slice, uint32_t dest_pitch = 1280,
                                       uint32_t dest_slice = 0) {
  rex::memory::Memory& memory = rex::testing::GetTestMemory();
  static const uint32_t vertices_physical = [&memory] {
    uint32_t address = memory.SystemHeapAlloc(4096, 4096, rex::memory::kSystemHeapPhysical);
    return memory.GetPhysicalAddress(address);
  }();
  // (0, 0), (1280, 0), (1280, 720) as big-endian floats.
  const uint32_t vertices[6] = {0, 0, 0x0000A044, 0, 0x0000A044, 0x00003444};
  std::memcpy(memory.TranslatePhysical(vertices_physical), vertices, sizeof(vertices));

  auto regs = std::make_unique<RegisterFile>();
  std::memset(regs->values, 0, sizeof(regs->values));
  xenos::xe_gpu_vertex_fetch_t vertex_fetch = {};
  vertex_fetch.type = xenos::FetchConstantType::kVertex;
  vertex_fetch.address = vertices_physical >> 2;
  vertex_fetch.endian = xenos::Endian::k8in32;
  vertex_fetch.size = 3 * 2;
  (*regs)[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0] = vertex_fetch.dword_0;
  (*regs)[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + 1] = vertex_fetch.dword_1;

  reg::RB_SURFACE_INFO surface_info = {};
  surface_info.surface_pitch = 1280;
  (*regs)[reg::RB_SURFACE_INFO::register_index] = surface_info.value;
  reg::PA_SC_WINDOW_SCISSOR_BR window_scissor_br = {};
  window_scissor_br.br_x = 1280;
  window_scissor_br.br_y = 720;
  (*regs)[reg::PA_SC_WINDOW_SCISSOR_BR::register_index] = window_scissor_br.value;
  reg::PA_SC_SCREEN_SCISSOR_BR screen_scissor_br = {};
  screen_scissor_br.br_x = 8192;
  screen_scissor_br.br_y = 8192;
  (*regs)[reg::PA_SC_SCREEN_SCISSOR_BR::register_index] = screen_scissor_br.value;
  reg::RB_COPY_DEST_INFO copy_dest_info = {};
  copy_dest_info.copy_dest_endian = xenos::Endian128::k8in32;
  copy_dest_info.copy_dest_array = 1;
  copy_dest_info.copy_dest_slice = dest_slice;
  copy_dest_info.copy_dest_format = xenos::ColorFormat::k_8_8_8_8;
  (*regs)[reg::RB_COPY_DEST_INFO::register_index] = copy_dest_info.value;
  reg::RB_COPY_DEST_PITCH copy_dest_pitch = {};
  copy_dest_pitch.copy_dest_pitch = dest_pitch;
  copy_dest_pitch.copy_dest_height = 720;
  (*regs)[reg::RB_COPY_DEST_PITCH::register_index] = copy_dest_pitch.value;
  (*regs)[XE_GPU_REG_RB_COPY_DEST_BASE] = 0x00100000;
  (*regs)[XE_GPU_REG_RB_COPY_SURFACE_SLICE] = surface_slice;

  draw_util::ResolveInfo info;
  REQUIRE(draw_util::GetResolveInfo(*regs, memory, 1, 1, xenos::kEdramTileCount, false, false,
                                    info));
  REQUIRE(info.coordinate_info.width_div_8 == 1280 / 8);
  REQUIRE(info.height_div_8 == 720 / 8);
  return info;
}

}  // namespace

TEST_CASE("Resolve to a volume takes the slice height from RB_COPY_SURFACE_SLICE",
          "[graphics][resolve]") {
  draw_util::ResolveInfo info = ResolveToVolume(1280 * 720);
  CHECK(info.copy_dest_coordinate_info.height_aligned_div_32 == 736 / 32);
  CHECK(info.copy_dest_extent_length != 0);
}

// Found by resolve_fuzzer: a slice height beyond what the shaders' 10-bit field holds (32736
// rows) was cut there, so the copy wrote outside the destination extent the render target
// caches request and mark as written.
TEST_CASE("Resolve to a volume with slices taller than the shaders take is dropped",
          "[graphics][resolve]") {
  draw_util::ResolveInfo info = ResolveToVolume(1280 * 40000);
  CHECK(info.copy_dest_extent_length == 0);
  // The largest height the field holds still copies.
  info = ResolveToVolume(1280 * 32736);
  CHECK(info.copy_dest_coordinate_info.height_aligned_div_32 == 1023);
  CHECK(info.copy_dest_extent_length != 0);
}

// Found by resolve_fuzzer: the end of the destination, 4.08 GB from its base here, was cut to
// 32 bits, so the render target caches got an 84 MB extent for a copy writing far beyond it.
TEST_CASE("Resolve to a volume ending beyond the guest's memory is dropped",
          "[graphics][resolve]") {
  draw_util::ResolveInfo info = ResolveToVolume(8192 * 32736, 8192, 7);
  CHECK(info.copy_dest_extent_length == 0);
  // The first 4 slices of the same volume end 88 MB from the base and still copy.
  info = ResolveToVolume(8192 * 32736, 8192, 3);
  CHECK(info.copy_dest_extent_length != 0);
}
