/**
 * @file        rex/input/button_icons.h
 * @brief       Which button icons the game's prompts should show: the game's
 *              own, PlayStation's or the bound keys (the button_icons setting)
 *
 * What a renderer (rex/graphics/pipeline/texture/button_icons.h) or a title's
 * own prompt code asks: the current set, a generation that changes whenever
 * the icons have to be made again, and the key bound to a button.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace rex::input {

enum class ButtonIconSet : uint32_t {
  kOriginal,
  kPlayStation,
  kKeyboard,
};

/// The set for a value of the button_icons setting; `last_used` is what "auto"
/// follows: the set of the device last used. Unknown values are "original".
ButtonIconSet SelectButtonIconSet(std::string_view setting, ButtonIconSet last_used);

/// Follows the settings from now on (button_icons and the keybind_* ones). Until
/// the first call the set stays kOriginal. Any thread, any number of times.
void StartButtonIcons();

/// Where the title's table is (rex/graphics/pipeline/texture/button_icons.h):
/// button_icons.toml in `folder`. The app gives the folder of its settings file
/// before the GPU starts; the executable's until then.
void SetButtonIconFolder(const std::filesystem::path& folder);
std::filesystem::path GetButtonIconTablePath();

ButtonIconSet GetButtonIconSet();

/// Changes whenever the icons to show do: another set, or another key while
/// the keys are shown. One atomic load; starts at 1.
uint32_t GetButtonIconGeneration();

/// The input system: a device whose icons are `set` was just used.
void NoteButtonIconDevice(ButtonIconSet set);

/// The key to show for a bind such as "Space,Semicolon" or "Shift+Up": the first
/// of the list, so the player chooses it by the order. Empty if there is none.
std::string FirstKey(std::string_view bind);

/// FirstKey of keybind_<button> ("a", "left_trigger", "dpad_up"...).
std::string GetButtonKey(std::string_view button);

}  // namespace rex::input
