/**
 * @file        ui/keybind_names_test.cpp
 * @brief       Tests for the key names binds accept
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/keybinds.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/virtual_key.h>

using rex::ui::ParseVirtualKey;
using rex::ui::VirtualKey;

TEST_CASE("Mouse buttons are bindable by name", "[ui][keybinds]") {
  CHECK(ParseVirtualKey("LMB") == VirtualKey::kLButton);
  CHECK(ParseVirtualKey("RMB") == VirtualKey::kRButton);
  CHECK(ParseVirtualKey("MMB") == VirtualKey::kMButton);
  // The side buttons.
  CHECK(ParseVirtualKey("MB4") == VirtualKey::kXButton1);
  CHECK(ParseVirtualKey("MB5") == VirtualKey::kXButton2);
  CHECK(ParseVirtualKey("MB6") == VirtualKey::kNone);
}

TEST_CASE("The mouse wheel is bindable by name", "[ui][keybinds]") {
  // Unassigned VK codes the mouse and keyboard driver presses per notch.
  CHECK(ParseVirtualKey("WheelUp") == static_cast<VirtualKey>(0x0E));
  CHECK(ParseVirtualKey("WheelDown") == static_cast<VirtualKey>(0x0F));
  CHECK(rex::ui::VirtualKeyToString(static_cast<VirtualKey>(0x0E)) == "WheelUp");
  CHECK(rex::ui::VirtualKeyToString(static_cast<VirtualKey>(0x0F)) == "WheelDown");
}

TEST_CASE("Left and right modifiers and the numpad dot are bindable by name", "[ui][keybinds]") {
  constexpr struct {
    const char* name;
    VirtualKey key;
    VirtualKey generic;
  } kKeys[] = {
      {"LShift", VirtualKey::kLShift, VirtualKey::kShift},
      {"RShift", VirtualKey::kRShift, VirtualKey::kShift},
      {"LCtrl", VirtualKey::kLControl, VirtualKey::kControl},
      {"RCtrl", VirtualKey::kRControl, VirtualKey::kControl},
      {"LAlt", VirtualKey::kLMenu, VirtualKey::kMenu},
      {"RAlt", VirtualKey::kRMenu, VirtualKey::kMenu},
      {"NumpadPeriod", VirtualKey::kDecimal, VirtualKey::kDecimal},
  };
  for (const auto& key : kKeys) {
    INFO(key.name);
    CHECK(ParseVirtualKey(key.name) == key.key);
    CHECK(rex::ui::VirtualKeyToString(key.key) == key.name);
    CHECK(rex::ui::GenericModifierKey(key.key) == key.generic);
  }
}

TEST_CASE("A key event has the generic modifier and its side", "[ui][keybinds]") {
  const rex::ui::KeyEvent sided(nullptr, VirtualKey::kShift, 1, false, true, false, false, false,
                                VirtualKey::kRShift);
  CHECK(sided.virtual_key() == VirtualKey::kShift);
  CHECK(sided.side_key() == VirtualKey::kRShift);
  const rex::ui::KeyEvent plain(nullptr, VirtualKey::kA, 1, false, false, false, false, false);
  CHECK(plain.side_key() == VirtualKey::kA);
}
