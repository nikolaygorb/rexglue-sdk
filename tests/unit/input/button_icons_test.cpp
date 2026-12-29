/**
 * @file        input/button_icons_test.cpp
 * @brief       Tests which button icons are shown and which key stands for a button
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/input/button_icons.h>

using namespace rex::input;

TEST_CASE("The button_icons setting chooses the set", "[input][button_icons]") {
  const ButtonIconSet keyboard = ButtonIconSet::kKeyboard;
  CHECK(SelectButtonIconSet("original", keyboard) == ButtonIconSet::kOriginal);
  CHECK(SelectButtonIconSet("playstation", keyboard) == ButtonIconSet::kPlayStation);
  CHECK(SelectButtonIconSet("keyboard", ButtonIconSet::kOriginal) == keyboard);
  CHECK(SelectButtonIconSet("auto", keyboard) == keyboard);
  CHECK(SelectButtonIconSet("auto", ButtonIconSet::kOriginal) == ButtonIconSet::kOriginal);
  CHECK(SelectButtonIconSet("", keyboard) == ButtonIconSet::kOriginal);
}

TEST_CASE("The table is in the folder of the settings file", "[input][button_icons]") {
  const std::filesystem::path beside_exe = rex::filesystem::GetExecutableFolder();
  CHECK(GetButtonIconTablePath() == beside_exe / "button_icons.toml");
  SetButtonIconFolder(beside_exe / "settings");
  CHECK(GetButtonIconTablePath() == beside_exe / "settings" / "button_icons.toml");
  // An app without a settings file.
  SetButtonIconFolder({});
  CHECK(GetButtonIconTablePath() == beside_exe / "button_icons.toml");
}

TEST_CASE("The key shown for a bind", "[input][button_icons]") {
  // The first of the list, whatever it is.
  CHECK(FirstKey("Space,Semicolon") == "Space");
  CHECK(FirstKey("C,Backspace,Quote") == "C");
  CHECK(FirstKey("Backspace,C") == "Backspace");
  CHECK(FirstKey(" RMB , I") == "RMB");
  CHECK(FirstKey("Shift+Up,H") == "Shift+Up");
  // Names the driver doesn't know bind nothing.
  CHECK(FirstKey("Nonsense,H") == "H");
  CHECK(FirstKey("Shift+,H") == "H");
  CHECK(FirstKey("").empty());
  CHECK(FirstKey(" , ,").empty());
}

TEST_CASE("The icons' generation follows the setting, the device and the keys",
          "[input][button_icons]") {
  StartButtonIcons();
  const std::string old_key = rex::cvar::GetFlagByName("keybind_a");
  NoteButtonIconDevice(ButtonIconSet::kOriginal);
  REQUIRE(rex::cvar::SetFlagByName("button_icons", "original"));
  REQUIRE(GetButtonIconSet() == ButtonIconSet::kOriginal);

  // The game's own icons: nothing else matters.
  uint32_t generation = GetButtonIconGeneration();
  NoteButtonIconDevice(ButtonIconSet::kPlayStation);
  REQUIRE(rex::cvar::SetFlagByName("keybind_a", "G"));
  CHECK(GetButtonIconGeneration() == generation);

  // The device used before the setting was changed counts.
  REQUIRE(rex::cvar::SetFlagByName("button_icons", "auto"));
  CHECK(GetButtonIconSet() == ButtonIconSet::kPlayStation);
  CHECK(GetButtonIconGeneration() != generation);

  generation = GetButtonIconGeneration();
  NoteButtonIconDevice(ButtonIconSet::kPlayStation);
  CHECK(GetButtonIconGeneration() == generation);
  NoteButtonIconDevice(ButtonIconSet::kKeyboard);
  CHECK(GetButtonIconSet() == ButtonIconSet::kKeyboard);
  CHECK(GetButtonIconGeneration() != generation);

  // A rebound key while keys are shown.
  generation = GetButtonIconGeneration();
  REQUIRE(rex::cvar::SetFlagByName("keybind_a", "H"));
  CHECK(GetButtonIconGeneration() != generation);
  CHECK(GetButtonKey("a") == "H");

  // Auto and the set it had chosen: the same icons.
  generation = GetButtonIconGeneration();
  REQUIRE(rex::cvar::SetFlagByName("button_icons", "keyboard"));
  CHECK(GetButtonIconGeneration() == generation);

  rex::cvar::SetFlagByName("keybind_a", old_key);
  rex::cvar::SetFlagByName("button_icons", "auto");
  NoteButtonIconDevice(ButtonIconSet::kOriginal);
}
