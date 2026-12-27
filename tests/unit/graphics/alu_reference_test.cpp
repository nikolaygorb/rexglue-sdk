/**
 * @file        graphics/alu_reference_test.cpp
 * @brief       Reference semantics of max4, muls_prev2, cube's major axis, dot
 *              products and predicate writes (ShaderInterpreter), which both
 *              translators implement
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include <rex/graphics/pipeline/shader/interpreter.h>
#include <rex/string/buffer.h>

#include "../test_memory.h"

using rex::graphics::ShaderInterpreter;

TEST_CASE("Shader interpreter rejects out of range execs and jumps", "[graphics][shader]") {
  using namespace rex::graphics;
  RegisterFile regs;
  auto& memory = rex::testing::GetTestMemory();
  auto run = [&](const std::array<uint32_t, 6>& code) {
    Shader shader(xenos::ShaderType::kVertex, 0, code.data(), code.size(), std::endian::native);
    rex::string::StringBuffer disasm;
    shader.AnalyzeUcode(disasm);
    REQUIRE(ShaderInterpreter::CanInterpretShader(shader));
    ShaderInterpreter interpreter(regs, memory);
    interpreter.SetShader(shader);
    std::fill_n(interpreter.temp_registers(), xenos::kMaxShaderTempRegisters * 4, 0.0f);
    return interpreter.Execute();
  };
  uint32_t exec_end = uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12;
  uint32_t retain = uint32_t(ucode::AluScalarOpcode::kRetainPrev) << 26;
  CHECK(run({1u | (1u << 12), exec_end, 0u, retain, 0u, 0u}));
  CHECK_FALSE(run({1u | (2u << 12), exec_end, 0u, retain, 0u, 0u}));
  // An unconditional jump to CF instruction 10, with one control flow pair.
  CHECK_FALSE(run({10u | (1u << 13),
                   (uint32_t(ucode::ControlFlowOpcode::kCondJmp) << 12) |
                       ((1u | (1u << 12)) << 16),
                   exec_end << 16, retain, 0u, 0u}));
}

TEST_CASE("Interpreter retains a saturated scalar without a destination write",
          "[graphics][shader]") {
  using namespace rex::graphics;
  const uint32_t code[] = {
      1u | (3u << 12), uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12, 0,
      uint32_t(ucode::AluScalarOpcode::kSetpClr) << 26, 0, 0,
      (uint32_t(ucode::AluScalarOpcode::kRetainPrev) << 26) | (1u << 25), 0, 0,
      (uint32_t(ucode::AluScalarOpcode::kRetainPrev) << 26) | (2u << 8) | (1u << 20), 0, 0,
  };
  Shader shader(xenos::ShaderType::kVertex, 0, code, std::size(code), std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm);
  RegisterFile regs;
  ShaderInterpreter interpreter(regs, rex::testing::GetTestMemory());
  REQUIRE(ShaderInterpreter::CanInterpretShader(shader));
  interpreter.SetShader(shader);
  std::fill_n(interpreter.temp_registers(), xenos::kMaxShaderTempRegisters * 4, 0.0f);
  REQUIRE(interpreter.Execute());
  CHECK(interpreter.temp_registers()[2 * 4] == 1.0f);
}

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

uint32_t Bits(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

float FromBits(uint32_t bits) {
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

float Max4(float x, float y, float z, float w) {
  const float lanes[4] = {x, y, z, w};
  return ShaderInterpreter::Max4(lanes);
}

}  // namespace

// edge cc7d8c583.
TEST_CASE("max4 is the greatest lane", "[graphics][shader][alu]") {
  CHECK(Max4(1.0f, 4.0f, 2.0f, 3.0f) == 4.0f);
  CHECK(Max4(-1.0f, -4.0f, -2.0f, -3.0f) == -1.0f);
  CHECK(Max4(kInf, 1.0f, 2.0f, 3.0f) == kInf);
  CHECK(Max4(1.0f, 2.0f, 3.0f, -kInf) == 3.0f);
}

TEST_CASE("max4 takes a NaN only from W", "[graphics][shader][alu]") {
  // A NaN in W is the result: no lane is >= a NaN.
  CHECK(std::isnan(Max4(1.0f, 2.0f, 3.0f, kNaN)));
  // NaNs in the other lanes are skipped.
  CHECK(Max4(kNaN, 2.0f, 3.0f, 1.0f) == 3.0f);
  CHECK(Max4(1.0f, kNaN, kNaN, 0.5f) == 1.0f);
  CHECK(Max4(kNaN, kNaN, kNaN, 7.0f) == 7.0f);
}

TEST_CASE("max4 keeps the lowest of equal lanes", "[graphics][shader][alu]") {
  // -0 and +0 are equal: X wins, whichever sign it has.
  CHECK(Bits(Max4(-0.0f, 0.0f, 0.0f, 0.0f)) == 0x80000000u);
  CHECK(Bits(Max4(0.0f, -0.0f, -0.0f, -0.0f)) == 0x00000000u);
  CHECK(Bits(Max4(-1.0f, -0.0f, 0.0f, -2.0f)) == 0x80000000u);
}

// edge 8adec000a.
TEST_CASE("muls_prev2 multiplies when ps > -FLT_MAX and src0.b > 0", "[graphics][shader][alu]") {
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 1.0f));
  // The -FLT_MAX "no value" marker and anything below it fail.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-FLT_MAX, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-kInf, 1.0f));
  // A +Inf ps or src0.b passes now (any infinity failed before).
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(kInf, 1.0f));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, kInf));
  // NaNs fail.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(kNaN, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, kNaN));
  // src0.b must be above 0.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -1.0f));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(-1.0f, FLT_MIN));
}

TEST_CASE("cube doubles the major axis like mul", "[graphics][shader][alu]") {
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(1.5f) == 3.0f);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-0.25f) == -0.5f);
  // A zero gives +0.
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(0.0f)) == 0x00000000u);
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(-0.0f)) == 0x00000000u);
  // An overflow is the largest finite value of its sign.
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(FLT_MAX) == FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-FLT_MAX) == -FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(0x1.0p127f) == FLT_MAX);
  // An infinite axis stays infinite.
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(kInf) == kInf);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-kInf) == -kInf);
  // A NaN keeps its bits (sign and payload).
  const float nan = FromBits(0xFFC12345u);
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(nan)) == 0xFFC12345u);
}

namespace {

// Runs a vertex shader of one exece with the ALU instructions (three dwords
// each) on the first temporary registers, and returns the four first registers.
std::array<float, 16> RunAlu(const std::vector<uint32_t>& alu,
                             const std::array<float, 16>& registers) {
  using namespace rex::graphics;
  std::vector<uint32_t> code = {1u | (uint32_t(alu.size() / 3) << 12),
                                uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12, 0u};
  code.insert(code.end(), alu.begin(), alu.end());
  Shader shader(xenos::ShaderType::kVertex, 0, code.data(), code.size(), std::endian::native);
  rex::string::StringBuffer disasm;
  shader.AnalyzeUcode(disasm);
  RegisterFile regs;
  ShaderInterpreter interpreter(regs, rex::testing::GetTestMemory());
  REQUIRE(ShaderInterpreter::CanInterpretShader(shader));
  interpreter.SetShader(shader);
  float* temp_registers = interpreter.temp_registers();
  std::fill_n(temp_registers, xenos::kMaxShaderTempRegisters * 4, 0.0f);
  std::copy(registers.begin(), registers.end(), temp_registers);
  REQUIRE(interpreter.Execute());
  std::array<float, 16> result;
  std::copy_n(temp_registers, result.size(), result.begin());
  return result;
}

// vector_opcode r3, r0, r1, r2 with the scalar operation on r2.w (no scalar
// destination); predicated: only if the predicate is set.
std::vector<uint32_t> Alu(rex::graphics::ucode::AluVectorOpcode vector_opcode,
                          rex::graphics::ucode::AluScalarOpcode scalar_opcode,
                          uint32_t vector_mask = 0b1111, bool predicated = false) {
  return {3u | (vector_mask << 16) | (uint32_t(scalar_opcode) << 26),
          predicated ? (1u << 27) | (1u << 28) : 0u,
          2u | (1u << 8) | (0u << 16) | (uint32_t(vector_opcode) << 24) | (0b111u << 29)};
}

}  // namespace

// edge d8572d792: ((w + z) + y) + x and (c + y) + x.
TEST_CASE("Dot products are summed from the last component down", "[graphics][shader][alu]") {
  using rex::graphics::ucode::AluScalarOpcode;
  using rex::graphics::ucode::AluVectorOpcode;
  auto run = [](AluVectorOpcode opcode, std::array<float, 4> terms, float addend) {
    return RunAlu(Alu(opcode, AluScalarOpcode::kRetainPrev),
                  {terms[0], terms[1], terms[2], terms[3], 1.0f, 1.0f, 1.0f, 1.0f, addend, 0.0f,
                   0.0f, 0.0f})[3 * 4];
  };
  // 1 is lost when it is added to 1e8, and not when 1e8 has been cancelled.
  CHECK(run(AluVectorOpcode::kDp4, {0.0f, 1.0f, -1e8f, 1e8f}, 0.0f) == 1.0f);
  CHECK(run(AluVectorOpcode::kDp4, {1e8f, -1e8f, 0.0f, 1.0f}, 0.0f) == 0.0f);
  CHECK(run(AluVectorOpcode::kDp3, {1.0f, -1e8f, 1e8f, 5.0f}, 0.0f) == 1.0f);
  CHECK(run(AluVectorOpcode::kDp3, {1e8f, -1e8f, 1.0f, 5.0f}, 0.0f) == 0.0f);
  CHECK(run(AluVectorOpcode::kDp2Add, {1.0f, -1e8f, 5.0f, 5.0f}, 1e8f) == 1.0f);
  CHECK(run(AluVectorOpcode::kDp2Add, {1e8f, -1e8f, 5.0f, 5.0f}, 1.0f) == 0.0f);
  // Swapping Z and W, as a depth prepass may do, keeps the bits.
  CHECK(Bits(run(AluVectorOpcode::kDp4, {0.1f, 0.7f, 1234.567f, -3.3f}, 0.0f)) ==
        Bits(run(AluVectorOpcode::kDp4, {0.1f, 0.7f, -3.3f, 1234.567f}, 0.0f)));
}

// rexglue db2de673 (console-tested).
TEST_CASE("The vector operation's predicate is kept if both operations write it",
          "[graphics][shader][alu]") {
  using rex::graphics::ucode::AluScalarOpcode;
  using rex::graphics::ucode::AluVectorOpcode;
  // The co-issued pair, then max r3, r0, r1 if the predicate is set.
  auto runs_predicated = [](AluVectorOpcode vector_opcode, AluScalarOpcode scalar_opcode) {
    std::vector<uint32_t> alu = Alu(vector_opcode, scalar_opcode, 0b0001);
    std::vector<uint32_t> second =
        Alu(AluVectorOpcode::kMax, AluScalarOpcode::kRetainPrev, 0b0010, true);
    alu.insert(alu.end(), second.begin(), second.end());
    // r0.w = r1.w = r2.w = 0, r0.y = 7.
    return RunAlu(alu, {0.0f, 7.0f})[3 * 4 + 1] == 7.0f;
  };
  // Vector true, scalar false.
  CHECK(runs_predicated(AluVectorOpcode::kSetpEqPush, AluScalarOpcode::kSetpClr));
  // Vector false, scalar true.
  CHECK_FALSE(runs_predicated(AluVectorOpcode::kSetpNePush, AluScalarOpcode::kSetpEq));
  // Only one of the two writes it.
  CHECK(runs_predicated(AluVectorOpcode::kSetpEqPush, AluScalarOpcode::kRetainPrev));
  CHECK(runs_predicated(AluVectorOpcode::kMax, AluScalarOpcode::kSetpEq));
  CHECK_FALSE(runs_predicated(AluVectorOpcode::kMax, AluScalarOpcode::kSetpClr));
}
