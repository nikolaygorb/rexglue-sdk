/**
 * @file        graphics/spirv_translator_test.cpp
 * @brief       SPIR-V translator: forward-only control flow and stacked
 *              texture fetches
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/format/ucode.h>
#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/pipeline/texture/point_fetch.h>
#include <rex/graphics/vulkan/geometry_shader_distances.h>
#include <rex/graphics/vulkan/transfer_component16.h>
#include <rex/graphics/xenos.h>
#include <rex/string/buffer.h>

REXCVAR_DECLARE(bool, spirv_forward_control_flow);
REXCVAR_DECLARE(bool, spirv_fast_zero_products);
REXCVAR_DECLARE(bool, spirv_signed_zero_inf_nan_preserve);

using namespace rex::graphics;

TEST_CASE("Stored vertex modifications require the corresponding distance features",
          "[graphics][spirv]") {
  for (bool clip : {false, true}) {
    for (bool cull : {false, true}) {
      SpirvShaderTranslator::Features features(true);
      features.clip_distance = clip;
      features.cull_distance = cull;
      SpirvShaderTranslator translator(features, false, false, false);
      SpirvShaderTranslator::Modification modification;
      CHECK(translator.SupportsVertexDistances(modification));
      modification.vertex.user_clip_plane_count = 2;
      CHECK(translator.SupportsVertexDistances(modification) == clip);
      modification.vertex.user_clip_plane_cull = 1;
      CHECK(translator.SupportsVertexDistances(modification) == cull);
      modification.vertex.user_clip_plane_cull = 0;
      modification.vertex.vertex_kill_and = 1;
      CHECK(translator.SupportsVertexDistances(modification) == (clip && cull));
      modification.vertex.user_clip_plane_count = 0;
      CHECK(translator.SupportsVertexDistances(modification) == cull);
    }
  }
}

TEST_CASE("Geometry culling requires all vertices outside any one plane", "[graphics][spirv]") {
  class EvaluatingBuilder : public SpirvBuilder {
   public:
    EvaluatingBuilder() : SpirvBuilder(spv::Spv_1_0, 0, nullptr) { makeEntryPoint("main"); }
    bool Evaluate(spv::Id id) const {
      const auto& instruction = *module.getInstruction(id);
      switch (instruction.getOpCode()) {
        case spv::OpConstantTrue:
          return true;
        case spv::OpConstantFalse:
          return false;
        case spv::OpLogicalAnd:
          return Evaluate(instruction.getIdOperand(0)) && Evaluate(instruction.getIdOperand(1));
        case spv::OpLogicalOr:
          return Evaluate(instruction.getIdOperand(0)) || Evaluate(instruction.getIdOperand(1));
        default:
          FAIL("Unexpected cull opcode");
          return false;
      }
    }
  };
  auto culled = [](const std::vector<std::vector<bool>>& negative, uint32_t first = 0) {
    EvaluatingBuilder builder;
    const spv::Id result = BuildPrimitiveCullCondition(
        builder, first, uint32_t(negative.size()), uint32_t(negative.front().size()),
        [&](uint32_t plane, uint32_t vertex) {
          return builder.makeBoolConstant(negative[plane][vertex]);
        });
    return builder.Evaluate(result);
  };
  CHECK(culled({{true, true, true}, {false, false, false}}));
  CHECK(culled({{false, false, false}, {true, true, true}}));
  CHECK_FALSE(culled({{true, true, false}, {false, true, true}}));
  CHECK_FALSE(culled({{true, true, true}, {false, true, true}}, 1));
}

TEST_CASE("Render target SNORM16 transfer uses a signed bit field base",
          "[graphics][spirv]") {
  SpirvBuilder builder(spv::Spv_1_0, 0, nullptr);
  spv::Id glsl = builder.import("GLSL.std.450");
  builder.addCapability(spv::CapabilityShader);
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  auto* entry = builder.makeEntryPoint("main");
  auto packed = builder.makeUintConstant(0x8001FFFF);
  for (uint32_t component = 0; component < 2; ++component) {
    UnpackTransferDest16Component(builder, glsl, packed, component, false, false);
  }
  builder.leaveFunction();
  builder.addExecutionMode(entry, spv::ExecutionModeOriginUpperLeft);
  builder.addEntryPoint(spv::ExecutionModelFragment, entry, "main");
  std::vector<uint32_t> words;
  builder.dump(words);
  std::map<uint32_t, uint32_t> types;
  uint32_t extracts = 0;
  for (size_t i = 5; i < words.size();) {
    uint32_t count = words[i] >> 16;
    REQUIRE(count != 0);
    REQUIRE(i + count <= words.size());
    uint32_t op = words[i] & 0xFFFF;
    if (op == spv::OpConstant || op == spv::OpBitcast) {
      types[words[i + 2]] = words[i + 1];
    }
    if (op == spv::OpBitFieldSExtract) {
      ++extracts;
      REQUIRE(types.contains(words[i + 3]));
      CHECK(types.at(words[i + 3]) == words[i + 1]);
    }
    i += count;
  }
  CHECK(extracts == 2);
}

namespace {

// One control flow instruction: its first dword and the 16 bits of its second.
struct Cf {
  uint32_t dword_0;
  uint32_t dword_1;
};

Cf Exec(uint32_t address, uint32_t count, uint32_t sequence, bool end) {
  return {address | (count << 12) | (sequence << 16),
          uint32_t(end ? ucode::ControlFlowOpcode::kExecEnd : ucode::ControlFlowOpcode::kExec)
              << 12};
}

// A jump taken when bool constant bool_index equals condition.
Cf CondJmp(uint32_t target, uint32_t bool_index, bool condition) {
  return {target, (bool_index << 2) | (uint32_t(condition) << 10) |
                      (uint32_t(ucode::ControlFlowOpcode::kCondJmp) << 12)};
}

// Packs the control flow instructions in pairs (a nop pads an odd count),
// followed by the instruction slots (3 dwords each).
std::vector<uint32_t> Program(std::vector<Cf> cf, const std::vector<uint32_t>& instructions) {
  if (cf.size() & 1) {
    cf.push_back({0, 0});
  }
  std::vector<uint32_t> ucode;
  for (size_t i = 0; i < cf.size(); i += 2) {
    const Cf& a = cf[i];
    const Cf& b = cf[i + 1];
    ucode.push_back(a.dword_0);
    ucode.push_back((a.dword_1 & 0xFFFF) | (b.dword_0 << 16));
    ucode.push_back((b.dword_0 >> 16) | (b.dword_1 << 16));
  }
  ucode.insert(ucode.end(), instructions.begin(), instructions.end());
  return ucode;
}

TEST_CASE("Earlier memory exports reach every control flow branch", "[graphics][shader]") {
  std::vector<Cf> cf(10, {0, 0});
  cf[0] = Exec(5, 1, 0, false);
  cf[1] = CondJmp(8, 0, true);
  cf[2] = CondJmp(6, 1, true);
  cf[3] = {6u | (1u << 13), uint32_t(ucode::ControlFlowOpcode::kCondJmp) << 12};
  cf[6] = Exec(6, 1, 0, true);
  cf[8] = Exec(5, 1, 0, false);
  cf[9] = Exec(6, 1, 0, true);
  const auto program = Program(cf, {33u | (1u << 15) | (0b1111u << 16), 0u, 0u,
                                    uint32_t(ucode::ExportRegister::kVSPosition) |
                                        (1u << 15) | (0b1111u << 16),
                                    0u, 0u});
  Shader shader(xenos::ShaderType::kVertex, 0, program.data(), program.size(),
                std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm);
  const auto& states = shader.cf_memexport_info();
  REQUIRE(states.size() == 10);
  CHECK(states[0].eM_potentially_written_before == 0);
  CHECK(states[4].eM_potentially_written_before == 0);
  CHECK(states[6].eM_potentially_written_before == 1);
  CHECK(states[8].eM_potentially_written_before == 1);
  CHECK(states[9].eM_potentially_written_before == 1);
}

// Translates a pixel shader; empty if the translation is not valid.
std::vector<uint8_t> TranslatePixelShader(
    const std::vector<uint32_t>& ucode, bool image_view_format_swizzle = true,
    SpirvShader::TextureFormatSpecialization texture_formats = {},
    uint32_t* lod_zero_candidate_mask = nullptr, uint32_t* texture_size_mask = nullptr,
    uint32_t scale4 = 4,
    SpirvShaderTranslator::Modification::DepthStencilMode depth_mode =
        SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers,
    bool quad_control = true, bool resolution_scale_native = false, bool param_gen = false) {
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(),
                     std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator::Features features(true);
  features.image_view_format_swizzle = image_view_format_swizzle;
  features.quad_control = quad_control;
  const uint32_t whole_scale = (scale4 + 3) / 4;
  SpirvShaderTranslator translator(features, false, false, false, whole_scale, whole_scale);
  translator.SetDrawResolutionScale4(scale4, scale4);
  SpirvShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  modification.pixel.depth_stencil_mode = depth_mode;
  modification.pixel.resolution_scale_native = resolution_scale_native;
  if (param_gen) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = 0;
  }
  SpirvShader::SpirvTranslation translation(shader, modification.value, texture_formats);
  if (!translator.TranslateAnalyzedShader(translation) || !translation.is_valid()) {
    return {};
  }
  if (lod_zero_candidate_mask) {
    *lod_zero_candidate_mask = shader.GetLodZeroCandidateMaskAfterTranslation();
  }
  if (texture_size_mask) {
    *texture_size_mask = shader.GetTextureSizeMaskAfterTranslation();
  }
  return translation.translated_binary();
}

// Counts the SPIR-V instructions with the opcode.
size_t CountSpirvOps(const std::vector<uint8_t>& binary, uint32_t opcode) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  size_t count = 0;
  // The header is 5 words.
  for (size_t i = 5; i < word_count;) {
    uint32_t word;
    std::memcpy(&word, binary.data() + i * sizeof(uint32_t), sizeof(word));
    uint32_t instruction_word_count = word >> 16;
    if (!instruction_word_count) {
      break;
    }
    if ((word & 0xFFFF) == opcode) {
      ++count;
    }
    i += instruction_word_count;
  }
  return count;
}

constexpr uint32_t kOpLoopMerge = 246;
constexpr uint32_t kOpSwitch = 251;

// exec (slot 2); (b0) jmp 3; exec (slot 3); 3: exece (slot 4). Three empty ALU
// instructions.
std::vector<uint32_t> ForwardJumpProgram() {
  return Program({Exec(2, 1, 0, false), CondJmp(3, 0, true), Exec(3, 1, 0, false),
                  Exec(4, 1, 0, true)},
                 std::vector<uint32_t>(9, 0));
}

}  // namespace

// ReGPU 40c0f90 (NV25): a shader whose jumps all go forward runs its blocks in
// order, without the loop and program counter switch.
TEST_CASE("Forward-only control flow has no loop or switch", "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, true);
  std::vector<uint8_t> forward = TranslatePixelShader(ForwardJumpProgram());
  REQUIRE_FALSE(forward.empty());
  CHECK(CountSpirvOps(forward, kOpSwitch) == 0);

  REXCVAR_SET(spirv_forward_control_flow, false);
  std::vector<uint8_t> looped = TranslatePixelShader(ForwardJumpProgram());
  REXCVAR_SET(spirv_forward_control_flow, true);
  REQUIRE_FALSE(looped.empty());
  CHECK(CountSpirvOps(looped, kOpSwitch) == 1);
  CHECK(CountSpirvOps(forward, kOpLoopMerge) + 1 == CountSpirvOps(looped, kOpLoopMerge));
}

TEST_CASE("A backward jump keeps the loop", "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, true);
  // exec (slot 2); 1: exec (slot 3); (b0) jmp 1; exece (slot 4).
  std::vector<uint8_t> binary = TranslatePixelShader(
      Program({Exec(2, 1, 0, false), Exec(3, 1, 0, false), CondJmp(1, 0, true),
               Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  REQUIRE_FALSE(binary.empty());
  CHECK(CountSpirvOps(binary, kOpSwitch) == 1);
  CHECK(CountSpirvOps(binary, kOpLoopMerge) >= 1);
}

namespace {

// tfetch3D r1, r0.xyz, tf0 with the given volume filters, computed LOD and
// fetch constant 2D filters, in one exece.
std::vector<uint32_t> StackedFetchProgram(xenos::TextureFilter vol_filter,
                                           uint32_t fetch_constant = 0,
                                           xenos::FetchOpDimension dimension =
                                               xenos::FetchOpDimension::k3DOrStacked) {
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  uint32_t fetch[3];
  // Opcode, source r0, destination r1, fetch constant, source swizzle xyz.
  fetch[0] = uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) |
             (fetch_constant << 20) | (0b10'01'00u << 26);
  // Destination swizzle xyzw, filters from the fetch constant, the volume
  // filters, computed LOD.
  fetch[1] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) | (kFetchConst << 14) |
             (kFetchConst << 16) | (uint32_t(vol_filter) << 24) | (uint32_t(vol_filter) << 26) |
             (1u << 28);
  fetch[2] = uint32_t(dimension) << 14;
  // One control flow pair, so the fetch is at slot 1 (sequence 0b01: fetch).
  return Program({Exec(1, 1, 0b01, true)}, {fetch[0], fetch[1], fetch[2]});
}

}  // namespace

// rexglue 545 (Z2): a stacked layer outside the stack with a clamp_z border
// mode is the border color, also for each layer of a linear filter between
// layers. The added code must translate for every volume filter choice.
TEST_CASE("Stacked texture fetches with layer filtering translate", "[graphics][shader][spirv]") {
  for (xenos::TextureFilter vol_filter :
       {xenos::TextureFilter::kPoint, xenos::TextureFilter::kLinear,
        xenos::TextureFilter::kUseFetchConst}) {
    CHECK_FALSE(TranslatePixelShader(StackedFetchProgram(vol_filter)).empty());
  }
}

namespace {
// Every incoming OpPhi label must actually branch to the block containing it.
bool StackedPhiPredecessorsAreValid(const std::vector<uint8_t>& binary) {
  const size_t count = binary.size() / sizeof(uint32_t);
  auto word = [&](size_t i) {
    uint32_t value;
    std::memcpy(&value, binary.data() + i * sizeof(uint32_t), sizeof(value));
    return value;
  };
  std::set<std::pair<uint32_t, uint32_t>> edges;
  std::vector<std::pair<uint32_t, uint32_t>> parents;
  uint32_t label = 0;
  for (size_t i = 5; i < count;) {
    const uint32_t size = word(i) >> 16;
    if (!size || i + size > count) return false;
    switch (word(i) & 0xFFFF) {
      case spv::OpLabel:
        label = word(i + 1);
        break;
      case spv::OpBranch:
        edges.emplace(label, word(i + 1));
        break;
      case spv::OpBranchConditional:
        edges.emplace(label, word(i + 2));
        edges.emplace(label, word(i + 3));
        break;
      case spv::OpSwitch:
        edges.emplace(label, word(i + 2));
        for (size_t j = i + 4; j < i + size; j += 2) edges.emplace(label, word(j));
        break;
      case spv::OpPhi:
        for (size_t j = i + 4; j < i + size; j += 2) parents.emplace_back(word(j), label);
        break;
    }
    i += size;
  }
  return std::all_of(parents.begin(), parents.end(), [&](const auto& parent) {
    return edges.contains(parent);
  });
}
}  // namespace

TEST_CASE("Console stacked clamp translates in native specialized and scaled draws", "[graphics][shader][spirv]") {
  const auto program = StackedFetchProgram(xenos::TextureFilter::kLinear, 0);
  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.dimension = xenos::DataDimension::k2DOrStacked;
  fetch.stacked = 1;
  fetch.size_2d.stack_depth = 3;
  for (uint32_t scale4 : {4u, 5u, 8u}) {
    for (bool native : {false, true}) {
      for (uint32_t mode : {0u, 1u, 3u, 7u}) {
        CAPTURE(scale4, native, mode);
        fetch.clamp_z = xenos::ClampMode(mode);
        SpirvShader::TextureFormatSpecialization formats;
        formats.AddFetchParameters(0, fetch);
        CHECK((formats.GetFetchParameters(1).clamp >> 16) == mode);
        formats.draw_state_known = true;
        formats.draw_stacked_layer_wrap = 1;
        auto binary = TranslatePixelShader(program, true, formats, nullptr, nullptr, scale4,
            SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers, true, native);
        REQUIRE_FALSE(binary.empty());
        CHECK(StackedPhiPredecessorsAreValid(binary));
      }
    }
  }
}

TEST_CASE("Cube fetch offset Z is ignored at scene and output scales", "[graphics][shader][spirv]") {
  const auto plain = StackedFetchProgram(xenos::TextureFilter::kPoint, 0,
                                        xenos::FetchOpDimension::kCube);
  for (uint32_t scale4 : {4u, 5u, 6u, 8u, 16u}) {
    for (bool native : {false, true}) {
      for (bool specialized : {false, true}) {
        SpirvShader::TextureFormatSpecialization formats;
        if (specialized) {
          formats.Set(0, formats.kNormalized | formats.kPoint);
          formats.scaled_slots = 1;
          formats.scaled_mask = native ? 0 : 1;
        }
        auto translate = [&](const std::vector<uint32_t>& program) {
          return TranslatePixelShader(program, true, formats, nullptr, nullptr, scale4,
              SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers, true, native);
        };
        const auto expected = translate(plain);
        REQUIRE_FALSE(expected.empty());
        for (uint32_t offset : {1u, 7u, 16u, 31u}) {
          auto program = plain;
          program.back() |= offset << 26;
          CAPTURE(scale4, native, specialized, offset);
          CHECK(translate(program) == expected);
        }
      }
    }
  }
}

TEST_CASE("Native depth bounds only reject quads with the exact polygon offset mode",
          "[graphics][shader][spirv]") {
  using DepthMode = SpirvShaderTranslator::Modification::DepthStencilMode;
  constexpr uint32_t kOpQuadAll = 5110;
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 0,
                                          xenos::FetchOpDimension::k2D);
  SpirvShader::TextureFormatSpecialization bounds;
  bounds.depth_bounds = true;
  CHECK_FALSE(bounds.empty());
  for (uint32_t scale4 : {4u, 5u, 6u, 8u, 16u}) {
    auto generic = TranslatePixelShader(program, true, {}, nullptr, nullptr, scale4,
                                        DepthMode::kPolygonOffset);
    auto pretest = TranslatePixelShader(program, true, bounds, nullptr, nullptr, scale4,
                                        DepthMode::kPolygonOffset);
    REQUIRE_FALSE(generic.empty());
    REQUIRE_FALSE(pretest.empty());
    CHECK(CountSpirvOps(generic, kOpQuadAll) == 0);
    CHECK(CountSpirvOps(pretest, kOpQuadAll) == 1);
    CHECK(TranslatePixelShader(program, true, bounds, nullptr, nullptr, scale4,
                               DepthMode::kPolygonOffset, false) == generic);
    CHECK(CountSpirvOps(TranslatePixelShader(program, true, bounds, nullptr, nullptr,
                                            scale4, DepthMode::kFloat24RoundingPolygonOffset),
                        kOpQuadAll) == 0);
  }
}

TEST_CASE("Texture format specialization applies only to the exact fetch slot and common bits",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpLoad = 61;
  using Formats = SpirvShader::TextureFormatSpecialization;
  auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  const auto generic = TranslatePixelShader(program);
  REQUIRE_FALSE(generic.empty());
  Formats other_slot;
  other_slot.Set(0, Formats::kNormalized | Formats::kPoint);
  CHECK(TranslatePixelShader(program, true, other_slot) == generic);
  Formats integer;
  integer.Set(31, Formats::kNormalized | Formats::kPoint | 8);
  CHECK(TranslatePixelShader(program, true, integer) == generic);
  for (uint32_t bits : {0u, Formats::kNormalized, Formats::kPoint,
                        Formats::kNormalized | Formats::kPoint}) {
    Formats matching;
    matching.Set(31, bits);
    auto specialized = TranslatePixelShader(program, true, matching);
    REQUIRE_FALSE(specialized.empty());
    CHECK(CountSpirvOps(specialized, kOpLoad) < CountSpirvOps(generic, kOpLoad));
  }
}

TEST_CASE("Explicit LOD zero replaces gradient samples only for the selected 2D fetch",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpImageSampleExplicitLod = 88;
  constexpr uint32_t kGrad = 4;
  constexpr uint32_t kLod = 2;
  auto count_image_operands = [](const std::vector<uint8_t>& binary, uint32_t operands) {
    std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
    std::memcpy(words.data(), binary.data(), binary.size());
    size_t matches = 0;
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
      if ((words[i] & 0xFFFF) == kOpImageSampleExplicitLod && (words[i] >> 16) >= 7 &&
          words[i + 5] == operands) {
        ++matches;
      }
    }
    return matches;
  };
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31,
                                            xenos::FetchOpDimension::k2D);
  SpirvShader::TextureFormatSpecialization formats;
  uint32_t candidates = 0;
  const auto baseline = TranslatePixelShader(program, true, {}, &candidates);
  REQUIRE_FALSE(baseline.empty());
  CHECK(candidates == UINT32_C(1) << 31);
  const auto grad_count = count_image_operands(baseline, kGrad);
  REQUIRE(grad_count != 0);
  formats.lod_zero = 1u;
  CHECK(TranslatePixelShader(program, true, formats) == baseline);
  formats.lod_zero = UINT32_C(1) << 31;
  const auto specialized = TranslatePixelShader(program, true, formats, &candidates);
  REQUIRE_FALSE(specialized.empty());
  CHECK(candidates == UINT32_C(1) << 31);
  CHECK(specialized.size() < baseline.size());
  CHECK(count_image_operands(specialized, kGrad) == 0);
  CHECK(count_image_operands(specialized, kLod) == grad_count);
  const auto stacked = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  CHECK(TranslatePixelShader(stacked, true, formats, &candidates) == TranslatePixelShader(stacked));
  CHECK(candidates == 0);
}

TEST_CASE("Known texture size replaces the exact fetch word", "[graphics][shader][spirv]") {
  constexpr uint32_t kOpLoad = 61;
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  const uint32_t slot = UINT32_C(1) << 31;
  uint32_t candidates = 0;
  const auto baseline = TranslatePixelShader(program, true, {}, nullptr, &candidates);
  REQUIRE_FALSE(baseline.empty());
  CHECK(candidates == slot);

  SpirvShader::TextureFormatSpecialization formats;
  formats.size_slots = 1;
  formats.size_words[0] = 128 - 1;
  CHECK(TranslatePixelShader(program, true, formats) == baseline);

  formats.size_slots |= slot;
  formats.size_words[1] = (256 - 1) | ((128 - 1) << 13);
  const auto specialized = TranslatePixelShader(program, true, formats, nullptr, &candidates);
  REQUIRE_FALSE(specialized.empty());
  CHECK(candidates == slot);
  CHECK(CountSpirvOps(specialized, kOpLoad) < CountSpirvOps(baseline, kOpLoad));
  formats.size_words[0] = 0;
  CHECK(TranslatePixelShader(program, true, formats) == specialized);
}

TEST_CASE("Known texture signedness is limited to the exact fetch slot",
          "[graphics][shader][spirv]") {
  using Formats = SpirvShader::TextureFormatSpecialization;
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  const auto baseline = TranslatePixelShader(program);
  REQUIRE_FALSE(baseline.empty());
  Formats other;
  other.SetSigns(30, Formats::kAllSigned);
  CHECK(TranslatePixelShader(program, true, other) == baseline);
  Formats mixed;
  mixed.SetSigns(31, 0x11);
  CHECK(TranslatePixelShader(program, true, mixed) == baseline);
  Formats unsigned_format;
  unsigned_format.SetSigns(31, 0);
  Formats signed_format;
  signed_format.SetSigns(31, Formats::kAllSigned);
  const auto unsigned_shader = TranslatePixelShader(program, true, unsigned_format);
  const auto signed_shader = TranslatePixelShader(program, true, signed_format);
  REQUIRE_FALSE(unsigned_shader.empty());
  REQUIRE_FALSE(signed_shader.empty());
  CHECK(CountSpirvOps(unsigned_shader, 61) + 1 == CountSpirvOps(baseline, 61));
  CHECK(CountSpirvOps(signed_shader, 61) + 1 == CountSpirvOps(baseline, 61));
  CHECK(unsigned_shader != signed_shader);
}

TEST_CASE("Known scaled texture view is limited to the exact fetch slot",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpLoad = 61;
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  const uint32_t slot = UINT32_C(1) << 31;
  SpirvShader::TextureFormatSpecialization scaled;
  scaled.scaled_slots = slot;
  scaled.scaled_mask = slot;
  CHECK(TranslatePixelShader(program, true, scaled) == TranslatePixelShader(program));
  for (uint32_t scale4 : {5u, 8u, 16u}) {
    const auto baseline = TranslatePixelShader(program, true, {}, nullptr, nullptr, scale4);
    REQUIRE_FALSE(baseline.empty());
    SpirvShader::TextureFormatSpecialization other;
    other.scaled_slots = 1u;
    other.scaled_mask = 1u;
    CHECK(TranslatePixelShader(program, true, other, nullptr, nullptr, scale4) == baseline);
    const auto known_scaled = TranslatePixelShader(program, true, scaled, nullptr, nullptr, scale4);
    auto unscaled = scaled;
    unscaled.scaled_mask = 0;
    const auto known_unscaled =
        TranslatePixelShader(program, true, unscaled, nullptr, nullptr, scale4);
    REQUIRE_FALSE(known_scaled.empty());
    REQUIRE_FALSE(known_unscaled.empty());
    CHECK(CountSpirvOps(known_scaled, kOpLoad) < CountSpirvOps(baseline, kOpLoad));
    CHECK(CountSpirvOps(known_unscaled, kOpLoad) < CountSpirvOps(baseline, kOpLoad));
    CHECK(known_scaled != known_unscaled);
  }
}

TEST_CASE("Known layer and LOD parameters use only texture fetch fields read by the shader",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpLoad = 61;
  const auto program = StackedFetchProgram(xenos::TextureFilter::kPoint, 31);
  const auto baseline = TranslatePixelShader(program);
  REQUIRE_FALSE(baseline.empty());

  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.dimension = xenos::DataDimension::k2DOrStacked;
  fetch.lod_bias = -16;
  fetch.exp_adjust = 1;
  SpirvShader::TextureFormatSpecialization formats;
  formats.AddFetchParameters(0, fetch);
  CHECK(TranslatePixelShader(program, true, formats) == baseline);
  formats.AddFetchParameters(31, fetch);
  const auto specialized = TranslatePixelShader(program, true, formats);
  REQUIRE_FALSE(specialized.empty());
  CHECK(CountSpirvOps(specialized, kOpLoad) < CountSpirvOps(baseline, kOpLoad));

  SpirvShader::TextureFormatSpecialization relocated;
  relocated.AddFetchParameters(0, fetch);
  fetch.base_address = 17;
  fetch.mip_address = 33;
  fetch.swizzle = 4;
  relocated.AddFetchParameters(31, fetch);
  CHECK(relocated == formats);

  SpirvShader::TextureFormatSpecialization changed_bias;
  changed_bias.AddFetchParameters(0, fetch);
  fetch.lod_bias = 4;
  changed_bias.AddFetchParameters(31, fetch);
  CHECK(TranslatePixelShader(program, true, changed_bias) != specialized);

  // The gradient exponent biases are ignored, so they make no new variants.
  SpirvShader::TextureFormatSpecialization gradient_bias;
  fetch.lod_bias = -16;
  gradient_bias.AddFetchParameters(0, fetch);
  fetch.lod_bias = 4;
  fetch.grad_exp_adjust_h = -3;
  fetch.grad_exp_adjust_v = 5;
  gradient_bias.AddFetchParameters(31, fetch);
  CHECK(gradient_bias == changed_bias);
}

TEST_CASE("Known stacked fetch parameters preserve every layer border color",
          "[graphics][shader][spirv]") {
  const auto program = StackedFetchProgram(xenos::TextureFilter::kLinear, 31);
  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.dimension = xenos::DataDimension::k2DOrStacked;
  fetch.clamp_z = xenos::ClampMode::kClampToBorder;
  SpirvShader::TextureFormatSpecialization black;
  black.AddFetchParameters(31, fetch);
  const auto black_shader = TranslatePixelShader(program, true, black);
  REQUIRE_FALSE(black_shader.empty());

  for (auto border : {xenos::BorderColor::k_ABGR_White, xenos::BorderColor::k_ACBYCR_Black,
                      xenos::BorderColor::k_ACBCRY_Black}) {
    fetch.border_color = border;
    SpirvShader::TextureFormatSpecialization formats;
    formats.AddFetchParameters(31, fetch);
    CHECK(formats.GetFetchParameters(UINT32_C(1) << 31).dimension_and_border ==
          (fetch.dword_5 & UINT32_C(0x603)));
    CHECK(formats != black);
    const auto shader = TranslatePixelShader(program, true, formats);
    REQUIRE_FALSE(shader.empty());
    CHECK(shader != black_shader);
  }
}

TEST_CASE("Exact fragment state specializes the flags and stacked wrapping at every scale",
          "[graphics][shader][spirv]") {
  const auto stacked = StackedFetchProgram(xenos::TextureFilter::kLinear, 31);
  const auto color = Program({Exec(1, 1, 0, true)},
                             {(1u << 15) | (0b1111u << 16), 0u,
                              (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  SpirvShader::TextureFormatSpecialization state;
  state.draw_state_known = true;
  state.draw_flags = uint32_t(xenos::CompareFunction::kAlways)
                     << SpirvShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  CHECK_FALSE(state.empty());
  for (uint32_t scale4 : {4u, 5u, 8u, 16u}) {
    const auto baseline = TranslatePixelShader(stacked, true, {}, nullptr, nullptr, scale4);
    auto wrapped = state;
    wrapped.draw_stacked_layer_wrap = UINT32_C(1) << 31;
    const auto clamp = TranslatePixelShader(stacked, true, state, nullptr, nullptr, scale4);
    const auto wrap = TranslatePixelShader(stacked, true, wrapped, nullptr, nullptr, scale4);
    REQUIRE_FALSE(clamp.empty());
    REQUIRE_FALSE(wrap.empty());
    CHECK(clamp != wrap);
    CHECK(CountSpirvOps(clamp, 61) < CountSpirvOps(baseline, 61));
    auto gamma = state;
    gamma.draw_flags |= SpirvShaderTranslator::kSysFlag_ConvertColor0ToGamma;
    auto alpha = state;
    alpha.draw_alpha_to_mask = 0x100;
    const auto ordinary_color = TranslatePixelShader(color, true, state, nullptr, nullptr, scale4);
    REQUIRE_FALSE(ordinary_color.empty());
    CHECK(TranslatePixelShader(color, true, gamma, nullptr, nullptr, scale4) != ordinary_color);
    CHECK(TranslatePixelShader(color, true, alpha, nullptr, nullptr, scale4) != ordinary_color);
  }
}

namespace {

constexpr uint32_t kOpLabel = 248;
constexpr uint32_t kOpPhi = 245;
constexpr uint32_t kOpExtInst = 12;
constexpr uint32_t kGlslStd450NMax = 80;

// Whether every OpPhi names only blocks the module has (a parent the builder
// left out makes the module invalid).
bool PhiParentsAreLabels(const std::vector<uint8_t>& binary) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  auto word = [&](size_t i) {
    uint32_t value;
    std::memcpy(&value, binary.data() + i * sizeof(uint32_t), sizeof(value));
    return value;
  };
  std::vector<uint32_t> labels;
  std::vector<uint32_t> parents;
  for (size_t i = 5; i < word_count;) {
    uint32_t instruction_word_count = word(i) >> 16;
    if (!instruction_word_count || i + instruction_word_count > word_count) {
      return false;
    }
    uint32_t opcode = word(i) & 0xFFFF;
    if (opcode == kOpLabel) {
      labels.push_back(word(i + 1));
    } else if (opcode == kOpPhi) {
      // Result type, result, then (value, parent) pairs.
      for (size_t j = i + 4; j < i + instruction_word_count; j += 2) {
        parents.push_back(word(j));
      }
    }
    i += instruction_word_count;
  }
  for (uint32_t parent : parents) {
    if (std::find(labels.begin(), labels.end(), parent) == labels.end()) {
      return false;
    }
  }
  return true;
}

bool HasUnsignedSignGuard(const std::vector<uint8_t>& binary, uint32_t mask) {
  uint32_t mask_id = 0;
  std::set<uint32_t> zero_ids;
  uint32_t masked_id = 0;
  uint32_t condition_id = 0;
  uint32_t current_label = 0;
  uint32_t fallback_label = 0;
  uint32_t merge_label = 0;
  bool fallback_has_switch = false;
  const size_t word_count = binary.size() / sizeof(uint32_t);
  const auto word = [&](size_t index) {
    uint32_t value;
    std::memcpy(&value, binary.data() + index * sizeof(value), sizeof(value));
    return value;
  };
  for (size_t index = 5; index < word_count;) {
    const uint32_t size = word(index) >> 16;
    const uint32_t opcode = word(index) & 0xFFFF;
    if (!size || index + size > word_count) {
      return false;
    }
    if (opcode == spv::OpConstant && size == 4) {
      if (word(index + 3) == mask) {
        mask_id = word(index + 2);
      } else if (word(index + 3) == 0) {
        zero_ids.insert(word(index + 2));
      }
    } else if (opcode == spv::OpBitwiseAnd && size == 5 && mask_id && word(index + 4) == mask_id) {
      masked_id = word(index + 2);
    } else if (opcode == spv::OpINotEqual && size == 5 && masked_id &&
               word(index + 3) == masked_id && zero_ids.contains(word(index + 4))) {
      condition_id = word(index + 2);
    } else if (opcode == spv::OpBranchConditional && size >= 4 && condition_id &&
               word(index + 1) == condition_id) {
      fallback_label = word(index + 2);
      merge_label = word(index + 3);
    } else if (opcode == spv::OpLabel) {
      current_label = word(index + 1);
    } else if (opcode == spv::OpSwitch && fallback_label && current_label == fallback_label) {
      fallback_has_switch = true;
    } else if (opcode == spv::OpPhi && merge_label && current_label == merge_label) {
      return fallback_has_switch;
    }
    index += size;
  }
  return false;
}

TEST_CASE("Texture fetch guards sign decoding with its own packed sign byte",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kSlot = 2;
  for (bool view_swizzle : {false, true}) {
    CAPTURE(view_swizzle);
    const auto binary =
        TranslatePixelShader(StackedFetchProgram(xenos::TextureFilter::kPoint, kSlot), view_swizzle);
    REQUIRE_FALSE(binary.empty());
    CHECK(HasUnsignedSignGuard(binary, UINT32_C(0xFF) << (8 * kSlot)));
    CHECK(CountSpirvOps(binary, kOpSwitch) >= 4);
    CHECK(PhiParentsAreLabels(binary));
  }
}

// Counts OpExtInst of the GLSL.std.450 instruction (any set: the translator
// imports only GLSL.std.450).
size_t CountGlslExtInst(const std::vector<uint8_t>& binary, uint32_t instruction) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  size_t count = 0;
  for (size_t i = 5; i < word_count;) {
    uint32_t first;
    std::memcpy(&first, binary.data() + i * sizeof(uint32_t), sizeof(first));
    uint32_t instruction_word_count = first >> 16;
    if (!instruction_word_count) {
      break;
    }
    if ((first & 0xFFFF) == kOpExtInst && instruction_word_count > 4) {
      uint32_t ext_instruction;
      std::memcpy(&ext_instruction, binary.data() + (i + 4) * sizeof(uint32_t),
                  sizeof(ext_instruction));
      count += ext_instruction == instruction;
    }
    i += instruction_word_count;
  }
  return count;
}

// One ALU instruction: the vector operation writes r1 (vector_mask), the
// scalar operation r2.x; every source is r0 with the identity swizzle.
std::vector<uint32_t> Alu(ucode::AluVectorOpcode vector_opcode, uint32_t vector_mask,
                          ucode::AluScalarOpcode scalar_opcode) {
  return {1u | (2u << 8) | (vector_mask << 16) | (0b0001u << 20) | (uint32_t(scalar_opcode) << 26),
          0u, (uint32_t(vector_opcode) << 24) | (0b111u << 29)};
}

// A pixel shader of one exece running the ALU instruction.
std::vector<uint32_t> AluProgram(const std::vector<uint32_t>& alu) {
  return Program({Exec(1, 1, 0, true)}, alu);
}

}  // namespace

TEST_CASE("SPIR-V rechecks predication after setp_clr", "[graphics][shader][spirv]") {
  auto program = [](ucode::AluScalarOpcode first) {
    auto alu = Alu(ucode::AluVectorOpcode::kMax, 1, first);
    alu[1] |= (1u << 27) | (1u << 28);
    auto second = Alu(ucode::AluVectorOpcode::kMax, 1, ucode::AluScalarOpcode::kRetainPrev);
    second[1] |= (1u << 27) | (1u << 28);
    alu.insert(alu.end(), second.begin(), second.end());
    return Program({Exec(1, 2, 0, true)}, alu);
  };
  auto unchanged = TranslatePixelShader(program(ucode::AluScalarOpcode::kRetainPrev));
  auto cleared = TranslatePixelShader(program(ucode::AluScalarOpcode::kSetpClr));
  REQUIRE_FALSE(unchanged.empty());
  REQUIRE_FALSE(cleared.empty());
  CHECK(CountSpirvOps(cleared, spv::OpBranchConditional) >
        CountSpirvOps(unchanged, spv::OpBranchConditional));
}

TEST_CASE("A saturated retain_prev is emitted even without a destination", "[graphics][shader][spirv]") {
  auto alu = Alu(ucode::AluVectorOpcode::kMax, 0, ucode::AluScalarOpcode::kRetainPrev);
  alu[0] &= ~(0xFu << 20);  // No scalar destination write.
  auto unchanged = TranslatePixelShader(AluProgram(alu));
  alu[0] |= 1u << 25;  // Saturate ps.
  auto clamped = TranslatePixelShader(AluProgram(alu));
  REQUIRE_FALSE(unchanged.empty());
  REQUIRE_FALSE(clamped.empty());
  CHECK(CountGlslExtInst(clamped, GLSLstd450NClamp) >
        CountGlslExtInst(unchanged, GLSLstd450NClamp));
}

// Counts the instructions with the opcode whose second operand is the float
// constant.
size_t CountSpirvOpsWithFloatOperand1(const std::vector<uint8_t>& binary, uint32_t opcode,
                                      float value) {
  std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(uint32_t));
  uint32_t constant_id = 0;
  size_t count = 0;
  // The header is 5 words.
  for (size_t i = 5; i < words.size() && (words[i] >> 16);) {
    const uint32_t word_count = words[i] >> 16;
    const uint32_t word_opcode = words[i] & 0xFFFF;
    if (word_opcode == spv::OpConstant && word_count == 4 &&
        words[i + 3] == std::bit_cast<uint32_t>(value)) {
      constant_id = words[i + 2];
    } else if (word_opcode == opcode && word_count == 5 && constant_id &&
               words[i + 4] == constant_id) {
      ++count;
    }
    i += word_count;
  }
  return count;
}

// A layer gradient above one layer per pixel minifies (it was tested with the
// opposite comparison).
TEST_CASE("Stacked fetches minify along layers above a gradient of one",
          "[graphics][shader][spirv]") {
  auto program = StackedFetchProgram(xenos::TextureFilter::kUseFetchConst);
  const auto computed = TranslatePixelShader(program);
  program.back() |= 1u;  // use_reg_gradients.
  const auto gradients = TranslatePixelShader(program);
  REQUIRE_FALSE(computed.empty());
  REQUIRE_FALSE(gradients.empty());
  CHECK(CountSpirvOpsWithFloatOperand1(gradients, spv::OpFOrdGreaterThan, 1.0f) ==
        CountSpirvOpsWithFloatOperand1(computed, spv::OpFOrdGreaterThan, 1.0f) + 1);
  CHECK(CountSpirvOpsWithFloatOperand1(gradients, spv::OpFOrdLessThan, 1.0f) ==
        CountSpirvOpsWithFloatOperand1(computed, spv::OpFOrdLessThan, 1.0f));
}

// edge 6a51130c9: the lerp factor between layers has 8 bits.
TEST_CASE("Stacked fetches quantize the layer lerp factor", "[graphics][shader][spirv]") {
  const auto point = TranslatePixelShader(StackedFetchProgram(xenos::TextureFilter::kPoint));
  const auto linear = TranslatePixelShader(StackedFetchProgram(xenos::TextureFilter::kLinear));
  REQUIRE_FALSE(point.empty());
  REQUIRE_FALSE(linear.empty());
  CHECK(CountSpirvOpsWithFloatOperand1(point, spv::OpFMul, 256.0f) == 0);
  CHECK(CountSpirvOpsWithFloatOperand1(linear, spv::OpFMul, 256.0f) == 1);
  CHECK(CountSpirvOpsWithFloatOperand1(linear, spv::OpFMul, 1.0f / 256.0f) == 1);
}

// rexglue db2de673: the semantics are checked on ShaderInterpreter
// (alu_reference_test.cpp), here the pair must translate and keep the predicate
// of the vector operation in an additional load.
TEST_CASE("The predicate of a co-issued vector setp is kept", "[graphics][shader][spirv]") {
  auto translate = [](ucode::AluScalarOpcode scalar_opcode) {
    return TranslatePixelShader(
        AluProgram(Alu(ucode::AluVectorOpcode::kSetpEqPush, 0b0001, scalar_opcode)));
  };
  const auto vector_only = translate(ucode::AluScalarOpcode::kRetainPrev);
  const auto both = translate(ucode::AluScalarOpcode::kSetpClr);
  REQUIRE_FALSE(vector_only.empty());
  REQUIRE_FALSE(both.empty());
  // The scalar operation's store and the one restoring the predicate.
  CHECK(CountSpirvOps(both, spv::OpStore) >= CountSpirvOps(vector_only, spv::OpStore) + 2);
}

// edge cc7d8c583, 8adec000a: max4 compares the lanes from W down (no NMax),
// cube doubles the major axis like mul, muls_prev2 takes its new condition.
// The semantics are checked on ShaderInterpreter (alu_reference_test.cpp);
// here every variant must translate to a module with valid OpPhi parents.
TEST_CASE("max4, cube and muls_prev2 translate", "[graphics][shader][spirv]") {
  for (uint32_t mask : {0b0001u, 0b0100u, 0b1111u}) {
    INFO("vector write mask " << mask);
    std::vector<uint8_t> max4 = TranslatePixelShader(
        AluProgram(Alu(ucode::AluVectorOpcode::kMax4, mask, ucode::AluScalarOpcode::kMulsPrev2)));
    REQUIRE_FALSE(max4.empty());
    CHECK(PhiParentsAreLabels(max4));
    CHECK(CountGlslExtInst(max4, kGlslStd450NMax) == 0);
    std::vector<uint8_t> cube = TranslatePixelShader(
        AluProgram(Alu(ucode::AluVectorOpcode::kCube, mask, ucode::AluScalarOpcode::kMulsPrev2)));
    REQUIRE_FALSE(cube.empty());
    CHECK(PhiParentsAreLabels(cube));
  }
}

// spirv_fast_zero_products: a multiplication of different registers compares
// its product (+-0 or NaN become +0) instead of min(|a|, |b|) with zero.
TEST_CASE("Fast zero products check the product, not the operands", "[graphics][shader][spirv]") {
  constexpr uint32_t kGlslStd450NMin = 79;
  constexpr uint32_t kOpFOrdNotEqual = 182;
  // mul r1, r0, r1 (the second operand register is 1).
  std::vector<uint32_t> alu =
      Alu(ucode::AluVectorOpcode::kMul, 0b1111, ucode::AluScalarOpcode::kRetainPrev);
  alu[2] |= 1u << 8;
  REXCVAR_SET(spirv_fast_zero_products, false);
  std::vector<uint8_t> exact = TranslatePixelShader(AluProgram(alu));
  REXCVAR_SET(spirv_fast_zero_products, true);
  std::vector<uint8_t> fast = TranslatePixelShader(AluProgram(alu));
  REXCVAR_SET(spirv_fast_zero_products, false);
  REQUIRE_FALSE(exact.empty());
  REQUIRE_FALSE(fast.empty());
  CHECK(CountGlslExtInst(exact, kGlslStd450NMin) > 0);
  CHECK(CountGlslExtInst(fast, kGlslStd450NMin) == 0);
  CHECK(CountSpirvOps(fast, kOpFOrdNotEqual) > CountSpirvOps(exact, kOpFOrdNotEqual));
}

// spirv_fast_zero_products left alone: on for Intel GPUs only; true from
// anywhere, or false set by a config or at runtime, is kept on every GPU.
TEST_CASE("Fast zero products default on Intel only while not set", "[graphics][shader][spirv]") {
  SpirvShaderTranslator::Features other(true);
  SpirvShaderTranslator::Features intel(true);
  intel.fast_zero_products_by_default = true;
  rex::cvar::ResetToDefault("spirv_fast_zero_products");
  CHECK_FALSE(SpirvShaderTranslator::FastZeroProducts(other));
  CHECK(SpirvShaderTranslator::FastZeroProducts(intel));
  REXCVAR_SET(spirv_fast_zero_products, true);
  CHECK(SpirvShaderTranslator::FastZeroProducts(other));
  CHECK(SpirvShaderTranslator::FastZeroProducts(intel));
  REQUIRE(rex::cvar::SetFlagByName("spirv_fast_zero_products", "false"));
  CHECK_FALSE(SpirvShaderTranslator::FastZeroProducts(other));
  CHECK_FALSE(SpirvShaderTranslator::FastZeroProducts(intel));
  rex::cvar::ResetToDefault("spirv_fast_zero_products");
  // The device's own features: only an Intel vendor id sets the default.
  CHECK_FALSE(SpirvShaderTranslator::Features(true).fast_zero_products_by_default);
}

// spirv_signed_zero_inf_nan_preserve false (experimental): only that
// capability and execution mode go, the other float controls stay.
TEST_CASE("Signed zero, Inf and NaN preservation can be left out alone",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpExecutionMode = 16;
  constexpr uint32_t kOpCapability = 17;
  const std::vector<uint32_t> alu =
      Alu(ucode::AluVectorOpcode::kMul, 0b1111, ucode::AluScalarOpcode::kRetainPrev);
  REXCVAR_SET(spirv_signed_zero_inf_nan_preserve, true);
  std::vector<uint8_t> preserved = TranslatePixelShader(AluProgram(alu));
  REXCVAR_SET(spirv_signed_zero_inf_nan_preserve, false);
  std::vector<uint8_t> left_out = TranslatePixelShader(AluProgram(alu));
  REXCVAR_SET(spirv_signed_zero_inf_nan_preserve, true);
  REQUIRE_FALSE(preserved.empty());
  REQUIRE_FALSE(left_out.empty());
  CHECK(CountSpirvOps(preserved, kOpCapability) == CountSpirvOps(left_out, kOpCapability) + 1);
  CHECK(CountSpirvOps(preserved, kOpExecutionMode) ==
        CountSpirvOps(left_out, kOpExecutionMode) + 1);
}

// edge 97f2e93ae: a conditional jump after an exece is in a block control
// flow never reaches; the program counter OpPhi must not name it.
TEST_CASE("A jump after exece leaves no OpPhi parent out of the module",
          "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, false);
  // exece (slot 2); (b0) jmp 3; exec (slot 3); 3: exece (slot 4).
  std::vector<uint8_t> binary = TranslatePixelShader(
      Program({Exec(2, 1, 0, true), CondJmp(3, 0, true), Exec(3, 1, 0, false), Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  // And the same with the jump backward, which keeps the loop with forward
  // control flow on too.
  std::vector<uint8_t> backward = TranslatePixelShader(
      Program({Exec(2, 1, 0, false), Exec(3, 1, 0, true), CondJmp(1, 0, true), Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  REXCVAR_SET(spirv_forward_control_flow, true);
  REQUIRE_FALSE(binary.empty());
  CHECK(PhiParentsAreLabels(binary));
  REQUIRE_FALSE(backward.empty());
  CHECK(PhiParentsAreLabels(backward));
}

namespace {

// Translates a vertex shader; empty if the translation is not valid.
std::vector<uint8_t> TranslateVertexShader(const std::vector<uint32_t>& ucode) {
  SpirvShader shader(xenos::ShaderType::kVertex, 0, ucode.data(), ucode.size(),
                     std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), false, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultVertexShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

}  // namespace

TEST_CASE("Rectangle shader function arrays have no ArrayStride decoration",
          "[graphics][shader][spirv]") {
  const auto ucode = Program(
      {Exec(1, 1, 0, true)},
      {uint32_t(ucode::ExportRegister::kVSPosition) | (1u << 15) | (0b1111u << 16), 0u,
       (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  for (bool cull : {false, true}) {
    SpirvShader shader(xenos::ShaderType::kVertex, 0, ucode.data(), ucode.size(),
                       std::endian::native);
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm);
    SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), false, false, false);
    SpirvShaderTranslator::Modification modification(translator.GetDefaultVertexShaderModification(
        shader.GetDynamicAddressableRegisterCount(0),
        Shader::HostVertexShaderType::kRectangleListAsTriangleStrip));
    modification.vertex.user_clip_plane_count = 3;
    modification.vertex.user_clip_plane_cull = cull;
    Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
    REQUIRE(translator.TranslateAnalyzedShader(*translation));
    REQUIRE(translation->is_valid());
    const auto& binary = translation->translated_binary();
    std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
    std::memcpy(words.data(), binary.data(), binary.size());
    std::set<uint32_t> strided, local_types;
    for (size_t i = 5; i < words.size();) {
      uint32_t count = words[i] >> 16;
      REQUIRE(count != 0);
      REQUIRE(i + count <= words.size());
      if ((words[i] & 0xFFFF) == spv::OpDecorate && count >= 3 &&
          words[i + 2] == spv::DecorationArrayStride) {
        strided.insert(words[i + 1]);
      }
      if ((words[i] & 0xFFFF) == spv::OpTypePointer && count == 4 &&
          words[i + 2] == spv::StorageClassFunction) {
        local_types.insert(words[i + 3]);
      }
      i += count;
    }
    for (uint32_t type : local_types) {
      CHECK_FALSE(strided.contains(type));
    }
  }
}

// edge 10e2b9646: a vertex shader's computed LOD without register gradients is
// that of zero gradients, which the register LOD doesn't bias, so the
// register LOD bit changes nothing there. In a pixel shader it still biases.
TEST_CASE("A vertex shader's computed LOD ignores the register LOD", "[graphics][shader][spirv]") {
  auto program = [](bool register_lod) {
    constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
    // tfetch2D r1, r0.xy, tf0: computed LOD, filters from the fetch constant.
    uint32_t fetch_0 = uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) | (0b0100u << 26);
    uint32_t fetch_1 = (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) |
                       (kFetchConst << 14) | (kFetchConst << 16) | (1u << 28) |
                       (uint32_t(register_lod) << 29);
    uint32_t fetch_2 = uint32_t(xenos::FetchOpDimension::k2D) << 14;
    return Program({Exec(1, 1, 0b01, true)}, {fetch_0, fetch_1, fetch_2});
  };
  std::vector<uint8_t> vertex_plain = TranslateVertexShader(program(false));
  std::vector<uint8_t> vertex_register = TranslateVertexShader(program(true));
  REQUIRE_FALSE(vertex_plain.empty());
  REQUIRE_FALSE(vertex_register.empty());
  CHECK(vertex_plain == vertex_register);
  std::vector<uint8_t> pixel_plain = TranslatePixelShader(program(false));
  std::vector<uint8_t> pixel_register = TranslatePixelShader(program(true));
  REQUIRE_FALSE(pixel_plain.empty());
  REQUIRE_FALSE(pixel_register.empty());
  CHECK(pixel_plain != pixel_register);
}

namespace {

constexpr uint32_t kOpUDiv = 134;

// A pixel shader exporting r0 to oC0 (so alpha to coverage is emitted),
// translated as the native renderer translates it at the draw resolution
// scale scale4 (in quarters), with the draw drawn at native resolution if
// `native_draw`.
std::vector<uint8_t> TranslateColorExport(uint32_t scale4, bool native_draw,
                                          bool interlock = false) {
  // max oC0, r0, r0: export (bit 15) to color 0, all components.
  const std::vector<uint32_t> ucode = Program(
      {Exec(1, 1, 0, true)}, {(1u << 15) | (0b1111u << 16), 0u,
                              (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  uint32_t whole_scale = (scale4 + 3) / 4;
  SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), true, true, interlock,
                                   whole_scale, whole_scale);
  translator.SetDrawResolutionScale4(scale4, scale4);
  SpirvShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  modification.pixel.resolution_scale_native = uint32_t(native_draw);
  Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

}  // namespace

TEST_CASE("Interlock source alpha saturate applies only to color",
          "[graphics][shader][spirv]") {
  const auto binary = TranslateColorExport(4, false, true);
  REQUIRE_FALSE(binary.empty());
  REQUIRE(binary.size() % sizeof(uint32_t) == 0);
  std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
  std::memcpy(words.data(), binary.data(), binary.size());
  const uint32_t first = uint32_t(xenos::BlendFactor::kSrcColor);
  const uint32_t last = uint32_t(xenos::BlendFactor::kOneMinusConstantAlpha);
  const uint32_t saturate = uint32_t(xenos::BlendFactor::kSrcAlphaSaturate);
  size_t color_switches = 0;
  size_t alpha_switches = 0;
  for (size_t i = 5; i < words.size();) {
    const uint32_t count = words[i] >> 16;
    REQUIRE(count != 0);
    REQUIRE(i + count <= words.size());
    if ((words[i] & 0xFFFF) == spv::OpSwitch && count >= 3) {
      std::set<uint32_t> cases;
      for (size_t operand = i + 3; operand + 1 < i + count; operand += 2) {
        cases.insert(words[operand]);
      }
      bool blend = true;
      for (uint32_t factor = first; factor <= last; ++factor) {
        blend &= cases.contains(factor);
      }
      if (blend) {
        // RGB has its own saturating factor, while alpha uses the default
        // branch (one). Both source and destination terms are generated.
        if (cases.contains(saturate)) {
          ++color_switches;
        } else {
          ++alpha_switches;
        }
      }
    }
    i += count;
  }
  // The interlock shader emits source and destination factor switches for
  // each of the four possible EDRAM samples.
  CHECK(color_switches == 8);
  CHECK(alpha_switches == 8);
  CHECK(PhiParentsAreLabels(binary));
}

// edge c34878339: with resolution scaling, every host pixel of a guest pixel
// takes that guest pixel's alpha to mask dither offset: the position is
// divided (x * 4 / scale4, for the native renderer's fractional scales too),
// once per axis, and not for a draw at native resolution.
TEST_CASE("Alpha to mask dithers per guest pixel at any resolution scale",
          "[graphics][shader][spirv]") {
  std::vector<uint8_t> unscaled = TranslateColorExport(4, false);
  REQUIRE_FALSE(unscaled.empty());
  CHECK(PhiParentsAreLabels(unscaled));
  const size_t base_divisions = CountSpirvOps(unscaled, kOpUDiv);
  for (uint32_t scale4 : {6u, 8u, 12u}) {
    INFO("scale4 " << scale4);
    std::vector<uint8_t> scaled = TranslateColorExport(scale4, false);
    REQUIRE_FALSE(scaled.empty());
    CHECK(PhiParentsAreLabels(scaled));
    CHECK(CountSpirvOps(scaled, kOpUDiv) == base_divisions + 2);
    std::vector<uint8_t> native_draw = TranslateColorExport(scale4, true);
    REQUIRE_FALSE(native_draw.empty());
    CHECK(CountSpirvOps(native_draw, kOpUDiv) == base_divisions);
  }
}

// edge 16d0a9e10, d8faca568, 6ce8a679e: the memory export conversions (NaN
// saturation, integer rounding, fixed-point normalization, float swap_rb)
// must translate in both stages (values in memexport_conversion_test.cpp).
TEST_CASE("Memory export translates", "[graphics][shader][spirv]") {
  // exece of one ALU instruction writing eM0 (export 33, all components).
  const std::vector<uint32_t> ucode = Program(
      {Exec(1, 1, 0, true)}, {33u | (1u << 15) | (0b1111u << 16), 0u,
                              (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> vertex = TranslateVertexShader(ucode);
  REQUIRE_FALSE(vertex.empty());
  CHECK(PhiParentsAreLabels(vertex));
  std::vector<uint8_t> pixel = TranslatePixelShader(ucode);
  REQUIRE_FALSE(pixel.empty());
  CHECK(PhiParentsAreLabels(pixel));
}

namespace {

// Upstream rexglue 02f0093e (BSD 3-Clause): the block that branches on whether
// a loop's count, extracted from its loop constant, is 0, and whether that
// block stores to the loop count or aL stack before branching.
struct LoopStartBranch {
  bool found = false;
  bool pushes_before_branch = false;
  bool pushes_anywhere = false;
};

std::string SpirvString(const std::vector<uint32_t>& words, size_t first, size_t end) {
  std::string name;
  for (size_t i = first; i < end; ++i) {
    for (uint32_t byte = 0; byte < 4; ++byte) {
      const char c = char((words[i] >> (byte * 8)) & 0xFF);
      if (!c) {
        return name;
      }
      name.push_back(c);
    }
  }
  return name;
}

LoopStartBranch FindLoopStartBranch(const std::vector<uint8_t>& binary) {
  constexpr uint32_t kOpName = 5;
  constexpr uint32_t kOpTypeInt = 21;
  constexpr uint32_t kOpConstant = 43;
  constexpr uint32_t kOpStore = 62;
  constexpr uint32_t kOpIEqual = 170;
  constexpr uint32_t kOpBitFieldUExtract = 203;
  constexpr uint32_t kOpLabel = 248;
  constexpr uint32_t kOpBranchConditional = 250;

  std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(uint32_t));
  std::set<uint32_t> loop_stacks;
  std::set<uint32_t> uint_types;
  std::set<uint32_t> uint_zeros;
  std::set<uint32_t> extracts;
  std::set<uint32_t> count_is_zero;
  LoopStartBranch result;
  bool block_pushes = false;
  for (size_t i = 5; i < words.size();) {
    const uint32_t opcode = words[i] & 0xFFFF;
    const uint32_t count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpName) {
      const std::string name = SpirvString(words, i + 2, i + count);
      if (name == "xe_var_loop_count" || name == "xe_var_loop_address") {
        loop_stacks.insert(words[i + 1]);
      }
    } else if (opcode == kOpTypeInt && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.count(words[i + 1]) &&
               words[i + 3] == 0) {
      uint_zeros.insert(words[i + 2]);
    } else if (opcode == kOpBitFieldUExtract) {
      extracts.insert(words[i + 2]);
    } else if (opcode == kOpIEqual && extracts.count(words[i + 3]) &&
               uint_zeros.count(words[i + 4])) {
      count_is_zero.insert(words[i + 2]);
    } else if (opcode == kOpLabel) {
      block_pushes = false;
    } else if (opcode == kOpStore && loop_stacks.count(words[i + 1])) {
      block_pushes = true;
      result.pushes_anywhere = true;
    } else if (opcode == kOpBranchConditional && count_is_zero.count(words[i + 1])) {
      result.found = true;
      result.pushes_before_branch |= block_pushes;
    }
    i += count;
  }
  return result;
}

}  // namespace

// Upstream rexglue 02f0093e: a loop with a count of 0 is skipped before its
// count and aL are pushed (as in DXBC), or the outer loop would continue with
// the stacks shifted.
TEST_CASE("A loop start skips a loop with a count of 0 before it pushes the loop stacks",
          "[graphics][shader][spirv]") {
  // loop_start i0, L3 (cf 0); exec 2, 1 (cf 1); loop_end i0, L1 (cf 2);
  // exece 2, 0 (cf 3). One ALU instruction: max r0, r0, r0.
  Cf loop_start = {3, uint32_t(ucode::ControlFlowOpcode::kLoopStart) << 12};
  Cf loop_end = {1, uint32_t(ucode::ControlFlowOpcode::kLoopEnd) << 12};
  const std::vector<uint32_t> ucode =
      Program({loop_start, Exec(2, 1, 0, false), loop_end, Exec(2, 0, 0, true)},
              {0b1111u << 16, 0u, (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> pixel = TranslatePixelShader(ucode);
  REQUIRE_FALSE(pixel.empty());
  const LoopStartBranch branch = FindLoopStartBranch(pixel);
  REQUIRE(branch.found);
  CHECK(branch.pushes_anywhere);
  CHECK_FALSE(branch.pushes_before_branch);
}

namespace {

std::vector<uint8_t> TranslatePixelShaderWithVotes(const std::vector<uint32_t>& ucode,
                                                   bool subgroup_vote) {
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator::Features features(true);
  features.subgroup_vote = subgroup_vote;
  SpirvShaderTranslator translator(features, false, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

constexpr uint32_t kOpGroupNonUniformAll = 334;
constexpr uint32_t kOpGroupNonUniformAny = 335;

}  // namespace

// xenia-edge eb6c4d45d: with subgroup votes, a predicated exec runs for the
// whole subgroup if the predicate passes in any lane; without, per lane.
TEST_CASE("A predicated exec votes over the subgroup when votes are supported",
          "[graphics][shader][spirv]") {
  // (p0) exece of one ALU instruction (max r0, r0, r0).
  const Cf exec_predicated_end = {
      1u | (1u << 12), (1u << 10) | (uint32_t(ucode::ControlFlowOpcode::kCondExecPredEnd) << 12)};
  const std::vector<uint32_t> ucode =
      Program({exec_predicated_end},
              {0b1111u << 16, 0u, (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> voted = TranslatePixelShaderWithVotes(ucode, true);
  REQUIRE_FALSE(voted.empty());
  CHECK(CountSpirvOps(voted, kOpGroupNonUniformAny) == 1);
  CHECK(CountSpirvOps(voted, kOpGroupNonUniformAll) == 0);
  CHECK(PhiParentsAreLabels(voted));
  std::vector<uint8_t> per_lane = TranslatePixelShaderWithVotes(ucode, false);
  REQUIRE_FALSE(per_lane.empty());
  CHECK(CountSpirvOps(per_lane, kOpGroupNonUniformAny) == 0);
}

namespace {

// tfetch2D r1, r0.xy, tf0 (computed LOD, filters from the fetch constant) with
// each of the offsets, in half texels as in the instruction, in one exece.
std::vector<uint32_t> OffsetFetchProgram(const std::vector<std::array<int32_t, 2>>& offsets,
                                         ucode::FetchOpcode last_opcode =
                                             ucode::FetchOpcode::kTextureFetch) {
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  std::vector<uint32_t> fetches;
  uint32_t sequence = 0;
  for (size_t i = 0; i < offsets.size(); ++i) {
    const ucode::FetchOpcode opcode =
        i + 1 == offsets.size() ? last_opcode : ucode::FetchOpcode::kTextureFetch;
    fetches.push_back(uint32_t(opcode) | (1 << 12) | (0b0100u << 26));
    fetches.push_back((0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) |
                      (kFetchConst << 14) | (kFetchConst << 16) | (1u << 28));
    fetches.push_back((uint32_t(xenos::FetchOpDimension::k2D) << 14) |
                      ((uint32_t(offsets[i][0]) & 0x1F) << 16) |
                      ((uint32_t(offsets[i][1]) & 0x1F) << 21));
    sequence |= 0b01u << (2 * i);
  }
  return Program({Exec(1, uint32_t(offsets.size()), sequence, true)}, fetches);
}

std::array<float, 2> AlignmentOffset(const std::vector<uint32_t>& ucode,
                                     uint32_t fetch_constant = 0) {
  Shader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm);
  return shader.GetTextureAlignmentOffset(fetch_constant);
}

}  // namespace

// edge 5d829fb1c, 8f2ab14eb.
TEST_CASE("The alignment part of the texture offsets is told from a kernel",
          "[graphics][shader]") {
  using Offset = std::array<float, 2>;
  // One fetch, or the same offset in all of them.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, 1}})) == Offset{0.5f, 0.5f});
  CHECK(AlignmentOffset(OffsetFetchProgram({{2, 0}, {2, 0}})) == Offset{1.0f, 0.0f});
  CHECK(AlignmentOffset(OffsetFetchProgram({{0, 0}})) == Offset{});
  // The offset along one axis only: a vertical blur at the texel center.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, -2}, {1, 0}, {1, 2}})) == Offset{0.5f, 0.0f});
  // Texel centers around the one at the pixel.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, 1}, {3, 1}, {1, 3}, {-1, 1}, {1, -1}})) ==
        Offset{0.5f, 0.5f});
  // Kernels centered on 0.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, 1}, {-1, 1}, {1, -1}, {-1, -1}})) == Offset{});
  CHECK(AlignmentOffset(OffsetFetchProgram({{0, 0}, {2, 0}, {-2, 0}})) == Offset{});
  // Filtered in the shader.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, 1}, {1, 1}},
                                           ucode::FetchOpcode::kGetTextureWeights)) == Offset{});
  // Another texture.
  CHECK(AlignmentOffset(OffsetFetchProgram({{1, 1}}), 1) == Offset{});
}

TEST_CASE("Scaled draws keep the alignment offset in guest texels", "[graphics][shader][spirv]") {
  using DepthStencilMode = SpirvShaderTranslator::Modification::DepthStencilMode;
  auto translate = [](const std::vector<uint32_t>& ucode, uint32_t scale4, bool alignment,
                      bool scale_native = false, bool param_gen = false,
                      bool host_half_pixel = false) {
    REXCVAR_SET(draw_resolution_scaled_texture_alignment, alignment);
    REXCVAR_SET(draw_resolution_scaled_half_pixel_offset, host_half_pixel);
    auto binary = TranslatePixelShader(ucode, true, {}, nullptr, nullptr, scale4,
                                       DepthStencilMode::kNoModifiers, true, scale_native,
                                       param_gen);
    REXCVAR_SET(draw_resolution_scaled_texture_alignment, true);
    REXCVAR_SET(draw_resolution_scaled_half_pixel_offset, false);
    REQUIRE_FALSE(binary.empty());
    return binary;
  };
  const auto aligned = OffsetFetchProgram({{1, 1}});
  const auto kernel = OffsetFetchProgram({{1, 1}, {-1, 1}, {1, -1}, {-1, -1}});
  constexpr uint32_t kOpSelect = spv::OpSelect;
  for (uint32_t scale4 : {5u, 6u, 8u, 12u}) {
    CAPTURE(scale4);
    const auto off = translate(aligned, scale4, false);
    const auto on = translate(aligned, scale4, true);
    // One selection by whether the texture is scaled for each axis.
    CHECK(CountSpirvOps(on, kOpSelect) == CountSpirvOps(off, kOpSelect) + 2);
    CHECK(translate(kernel, scale4, true) == translate(kernel, scale4, false));
    // The scene drawn at 1x for an upscaler must not change at all.
    CHECK(translate(aligned, scale4, true, true) == translate(aligned, scale4, false, true));
    // Offsets from the pixel's own position, and half-pixel offsets in host pixels.
    CHECK(translate(aligned, scale4, true, false, true) ==
          translate(aligned, scale4, false, false, true));
    CHECK(translate(aligned, scale4, true, false, false, true) == off);
  }
  // Nothing to do without scaling.
  CHECK(translate(aligned, 4, true) == translate(aligned, 4, false));
}

// edge 297b4e531: a fetch with point filters of its own rounds a scaled integer
// too, if the filters it leaves to the fetch constant don't blend.
TEST_CASE("Point filters of a fetch instruction round scaled integers",
          "[graphics][shader][spirv]") {
  constexpr uint32_t kOpConstant = 43;
  constexpr uint32_t kOpLogicalOr = 166;
  constexpr uint32_t kPoint = uint32_t(xenos::TextureFilter::kPoint);
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  constexpr uint32_t kFilters = 0x1FF << 12;
  const auto set_filters = [&](std::vector<uint32_t> program, uint32_t mag_min, uint32_t mip,
                               uint32_t aniso) {
    uint32_t& word = program[program.size() - 2];
    word = (word & ~kFilters) | (mag_min << 12) | (mag_min << 14) | (mip << 16) | (aniso << 18);
    return program;
  };
  // Whether the module has the 32-bit constant.
  const auto has_constant = [&](const std::vector<uint8_t>& binary, uint32_t value) {
    std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
    std::memcpy(words.data(), binary.data(), binary.size());
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      if (words[i] == ((4u << 16) | kOpConstant) && words[i + 3] == value) {
        return true;
      }
    }
    return false;
  };
  constexpr uint32_t kNoAniso = texture_util::kScaleBitsNoAnisotropy;
  constexpr uint32_t kNoMipBlend = texture_util::kScaleBitsNoMipBlend;
  constexpr uint32_t kAnisoConst = uint32_t(xenos::AnisoFilter::kUseFetchConst);
  const auto plain =
      StackedFetchProgram(xenos::TextureFilter::kPoint, 0, xenos::FetchOpDimension::k2D);
  for (uint32_t scale4 : {4u, 6u, 8u}) {
    for (bool native : {false, true}) {
      CAPTURE(scale4, native);
      const auto translate = [&](const std::vector<uint32_t>& program,
                                 SpirvShader::TextureFormatSpecialization formats = {}) {
        return TranslatePixelShader(
            program, true, formats, nullptr, nullptr, scale4,
            SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers, true, native);
      };
      const auto from_constant =
          translate(set_filters(plain, kFetchConst, kFetchConst, kAnisoConst));
      const auto from_instruction = translate(set_filters(plain, kPoint, kFetchConst, kAnisoConst));
      REQUIRE_FALSE(from_constant.empty());
      REQUIRE_FALSE(from_instruction.empty());
      CHECK_FALSE(has_constant(from_constant, kNoAniso | kNoMipBlend));
      CHECK(has_constant(from_instruction, kNoAniso | kNoMipBlend));
      CHECK(CountSpirvOps(from_instruction, kOpLogicalOr) ==
            CountSpirvOps(from_constant, kOpLogicalOr) + 1);

      const auto own_mip = translate(set_filters(plain, kPoint, kPoint, kAnisoConst));
      CHECK(has_constant(own_mip, kNoAniso));
      CHECK_FALSE(has_constant(own_mip, kNoAniso | kNoMipBlend));

      // The bits come with the scale bits, so known fetch parameters, which have
      // no filters, keep the check.
      xenos::xe_gpu_texture_fetch_t fetch = {};
      SpirvShader::TextureFormatSpecialization formats;
      formats.AddFetchParameters(0, fetch);
      const auto known = translate(set_filters(plain, kPoint, kFetchConst, kAnisoConst), formats);
      REQUIRE_FALSE(known.empty());
      CHECK(has_constant(known, kNoAniso | kNoMipBlend));
    }
  }
  // Layers have filters of their own.
  const auto stacked = TranslatePixelShader(set_filters(
      StackedFetchProgram(xenos::TextureFilter::kPoint), kPoint, kFetchConst, kAnisoConst));
  REQUIRE_FALSE(stacked.empty());
  CHECK_FALSE(has_constant(stacked, kNoAniso | kNoMipBlend));
}
