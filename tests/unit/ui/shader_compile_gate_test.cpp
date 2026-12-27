/**
 * @file        ui/shader_compile_gate_test.cpp
 * @brief       When the shader compilation screen is shown and the title is started
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/shader_compile_gate.h>

using namespace rex::ui;
using namespace std::chrono_literals;
using Gate = ShaderCompileGate;
using State = Gate::State;

namespace {
const Gate::Clock::time_point kStart{std::chrono::hours(1)};
}  // namespace

TEST_CASE("Shader compile gate: a short wait shows nothing", "[ui][shader_compile]") {
  Gate gate(kStart, 750ms);
  CHECK(gate.Update(kStart, false, 0, 0, false) == State::kWaiting);
  CHECK(gate.Update(kStart + 300ms, true, 5, 900, false) == State::kWaiting);
  CHECK(gate.Update(kStart + 700ms, true, 900, 900, false) == State::kDone);
  // Over for good.
  CHECK(gate.Update(kStart + 2s, true, 1, 900, false) == State::kDone);
}

TEST_CASE("Shader compile gate: nothing stored starts at once", "[ui][shader_compile]") {
  Gate gate(kStart, 750ms);
  // Not before the storage is read, though.
  CHECK(gate.Update(kStart, false, 0, 0, false) == State::kWaiting);
  CHECK(gate.Update(kStart + 5ms, true, 0, 0, false) == State::kDone);
}

TEST_CASE("Shader compile gate: a long wait shows the screen, not a flash of it",
          "[ui][shader_compile]") {
  Gate gate(kStart, 750ms);
  CHECK(gate.Update(kStart + 749ms, true, 1, 9, false) == State::kWaiting);
  CHECK(gate.Update(kStart + 750ms, true, 2, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 800ms, true, 9, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 1249ms, true, 9, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 1250ms, true, 9, 9, false) == State::kDone);
}

TEST_CASE("Shader compile gate: no delay shows the screen at every start", "[ui][shader_compile]") {
  Gate gate(kStart, 0ms);
  // Also with everything ready already.
  CHECK(gate.Update(kStart, true, 9, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 499ms, true, 9, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 500ms, true, 9, 9, false) == State::kDone);

  Gate later(kStart, 2s);
  CHECK(later.Update(kStart + 1999ms, true, 1, 9, false) == State::kWaiting);
  CHECK(later.Update(kStart + 2s, true, 1, 9, false) == State::kShown);
}

TEST_CASE("Shader compile gate: the player can skip", "[ui][shader_compile]") {
  Gate gate(kStart, 750ms);
  CHECK(gate.Update(kStart + 1s, true, 1, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 1010ms, true, 1, 9, true) == State::kSkipped);
}

TEST_CASE("Shader compile gate: a stall doesn't hold the start", "[ui][shader_compile]") {
  Gate gate(kStart, 750ms);
  CHECK(gate.Update(kStart + 1s, true, 1, 9, false) == State::kShown);
  // Slow, but moving: as long as it takes.
  CHECK(gate.Update(kStart + 60s, true, 2, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 119s, true, 3, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 178s, true, 3, 9, false) == State::kShown);
  CHECK(gate.Update(kStart + 179s, true, 3, 9, false) == State::kStalled);

  // The storage never read.
  Gate never(kStart, 750ms);
  CHECK(never.Update(kStart + 59s, false, 0, 0, false) == State::kShown);
  CHECK(never.Update(kStart + 60s, false, 0, 0, false) == State::kStalled);
}

TEST_CASE("Shader compile bar moves forward only, and ends full", "[ui][shader_compile]") {
  // Nothing to count yet.
  CHECK(AdvanceShaderCompileBar(0.0f, 0, 0, 0.016f) == 0.0f);
  const float first = AdvanceShaderCompileBar(0.0f, 50, 100, 0.016f);
  CHECK(first > 0.0f);
  CHECK(first < 0.5f);
  CHECK(AdvanceShaderCompileBar(0.6f, 50, 100, 0.016f) == 0.6f);
  CHECK(AdvanceShaderCompileBar(0.6f, 90, 100, 0.0f) == 0.6f);
  // More done than there is: full, not over.
  CHECK(AdvanceShaderCompileBar(0.0f, 200, 100, 10.0f) == 1.0f);
  float bar = 0.0f;
  for (int i = 0; i < 60; ++i) {
    const float next = AdvanceShaderCompileBar(bar, 100, 100, 1.0f / 60.0f);
    CHECK(next >= bar);
    bar = next;
  }
  CHECK(bar == 1.0f);
}

TEST_CASE("Shader compile text", "[ui][shader_compile]") {
  CHECK(FormatShaderCompileText("Shader compilation...", 12, 983) ==
        "Shader compilation... (12/983)");
  CHECK(FormatShaderCompileText("Shader compilation...", 0, 0) == "Shader compilation...");
  CHECK(FormatShaderCompileText("Shader compilation...", 7, 5) == "Shader compilation... (5/5)");
  // Always readable, never brighter than opaque.
  for (int i = 0; i < 400; ++i) {
    const float alpha = ShaderCompilePulse(float(i) * 0.01f);
    CHECK(alpha >= 0.44f);
    CHECK(alpha <= 1.001f);
  }
  CHECK(ShaderCompilePulse(0.0f) > 0.99f);
}
