/**
 * @file        graphics/shader_hold_test.cpp
 * @brief       How long a loading screen stays for shaders
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/shader_hold.h>

using rex::graphics::ShaderHold;
using namespace std::chrono_literals;

namespace {
const ShaderHold::Clock::time_point kStart{std::chrono::hours(1)};
}  // namespace

TEST_CASE("Shader hold: until everything is made", "[graphics][shader_hold]") {
  ShaderHold hold;
  CHECK(hold.Update(kStart, 30, 5000ms));
  CHECK(hold.Update(kStart + 500ms, 12, 5000ms));
  CHECK_FALSE(hold.Update(kStart + 900ms, 0, 5000ms));
  CHECK(hold.held() == 900ms);
  // The game goes on, whatever it creates next.
  CHECK_FALSE(hold.Update(kStart + 1000ms, 8, 5000ms));
  CHECK_FALSE(hold.Update(kStart + 1900ms, 4, 5000ms));
}

TEST_CASE("Shader hold: nothing to wait for", "[graphics][shader_hold]") {
  ShaderHold hold;
  CHECK_FALSE(hold.Update(kStart, 0, 5000ms));
  CHECK_FALSE(hold.Update(kStart + 16ms, 5, 5000ms));
}

TEST_CASE("Shader hold: not for longer than allowed", "[graphics][shader_hold]") {
  ShaderHold hold;
  uint32_t left = 1000;
  for (auto time = 0ms; time < 2000ms; time += 100ms) {
    CHECK(hold.Update(kStart + time, --left, 2000ms));
  }
  CHECK_FALSE(hold.Update(kStart + 2000ms, --left, 2000ms));

  ShaderHold off;
  CHECK_FALSE(off.Update(kStart, 10, 0ms));
}

TEST_CASE("Shader hold: not when nothing gets done", "[graphics][shader_hold]") {
  ShaderHold hold;
  CHECK(hold.Update(kStart, 7, 5000ms));
  CHECK(hold.Update(kStart + 600ms, 6, 5000ms));
  CHECK(hold.Update(kStart + 1500ms, 6, 5000ms));
  CHECK_FALSE(hold.Update(kStart + 1600ms, 6, 5000ms));
}

TEST_CASE("Shader hold: again for the next load", "[graphics][shader_hold]") {
  ShaderHold hold;
  CHECK(hold.Update(kStart, 7, 300ms));
  CHECK_FALSE(hold.Update(kStart + 300ms, 6, 300ms));
  const auto next = kStart + 300ms + ShaderHold::kNextLoadAfter;
  CHECK(hold.Update(next, 6, 300ms));
  CHECK_FALSE(hold.Update(next + 100ms, 0, 300ms));
  CHECK(hold.held() == 100ms);
}
