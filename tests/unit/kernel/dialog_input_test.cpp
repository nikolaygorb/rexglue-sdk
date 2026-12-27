/**
 * @file        kernel/dialog_input_test.cpp
 * @brief       Tests for what the system dialogs take from a gamepad and a text
 *              box
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>

#include <rex/input/input.h>
#include <rex/kernel/xam/dialog_input.h>

using namespace rex::input;
using rex::kernel::xam::DialogButtons;
using rex::kernel::xam::DialogPad;
using rex::kernel::xam::FitUtf16Length;

TEST_CASE("The left stick moves in a dialog like the d-pad", "[kernel][ui]") {
  static_assert(DialogButtons(0, 0, 0) == 0);
  // A stick at rest, off its centre.
  static_assert(DialogButtons(0, 9000, -9000) == 0);
  static_assert(DialogButtons(0, 30000, 0) == X_INPUT_GAMEPAD_DPAD_RIGHT);
  static_assert(DialogButtons(0, -32768, 0) == X_INPUT_GAMEPAD_DPAD_LEFT);
  static_assert(DialogButtons(0, 0, 32767) == X_INPUT_GAMEPAD_DPAD_UP);
  static_assert(DialogButtons(0, 0, -32768) == X_INPUT_GAMEPAD_DPAD_DOWN);
  static_assert(DialogButtons(X_INPUT_GAMEPAD_A, 0, 30000) ==
                (X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_DPAD_UP));
  // Buttons a dialog has no use for stay out of it.
  static_assert(DialogButtons(X_INPUT_GAMEPAD_X | X_INPUT_GAMEPAD_GUIDE | X_INPUT_GAMEPAD_B, 0,
                              0) == X_INPUT_GAMEPAD_B);
  SUCCEED();
}

TEST_CASE("The press that made the title ask does not answer the dialog", "[kernel][ui]") {
  DialogPad pad;
  // A is still down when the dialog appears.
  pad.Update(X_INPUT_GAMEPAD_A);
  CHECK(pad.Take() == 0);
  pad.Update(X_INPUT_GAMEPAD_A | X_INPUT_GAMEPAD_DPAD_RIGHT);
  CHECK(pad.Take() == X_INPUT_GAMEPAD_DPAD_RIGHT);
  pad.Update(0);
  CHECK(pad.Take() == 0);
  // Pressed again, it is an answer.
  pad.Update(X_INPUT_GAMEPAD_A);
  CHECK(pad.Take() == X_INPUT_GAMEPAD_A);
  CHECK(pad.Take() == X_INPUT_GAMEPAD_A);
  pad.Update(0);
  CHECK(pad.Take() == 0);
}

TEST_CASE("A press shorter than a frame reaches the dialog", "[kernel][ui]") {
  DialogPad pad;
  pad.Update(0);
  pad.Update(X_INPUT_GAMEPAD_B);
  pad.Update(0);
  CHECK(pad.Take() == X_INPUT_GAMEPAD_B);
  CHECK(pad.Take() == 0);
}

TEST_CASE("Keyboard text is cut to the title's UTF-16 buffer", "[kernel][ui]") {
  CHECK(FitUtf16Length("", 0) == 0);
  CHECK(FitUtf16Length("name", 8) == 4);
  CHECK(FitUtf16Length("name", 4) == 4);
  CHECK(FitUtf16Length("name", 2) == 2);
  CHECK(FitUtf16Length("name", 0) == 0);
  // Two bytes a letter: as many letters as Latin ones.
  const std::string cyrillic = "\xD0\x98\xD0\xB3\xD1\x80\xD0\xBE\xD0\xBA";
  CHECK(FitUtf16Length(cyrillic, 5) == cyrillic.size());
  CHECK(FitUtf16Length(cyrillic, 3) == 6);
  // Three bytes and one unit; four bytes and two units, never half of them.
  const std::string mixed = "\xE2\x82\xAC\xF0\x9F\x98\x80!";
  CHECK(FitUtf16Length(mixed, 1) == 3);
  CHECK(FitUtf16Length(mixed, 2) == 3);
  CHECK(FitUtf16Length(mixed, 3) == 7);
  CHECK(FitUtf16Length(mixed, 4) == 8);
}
