/**
 * @file        input/button_icons.cpp
 * @brief       The button_icons setting and what it resolves to
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/button_icons.h>

#include <atomic>
#include <mutex>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/ui/keybinds.h>

REXCVAR_DEFINE_STRING(button_icons, "auto", "Input",
                      "Button icons in the game's prompts, for a title that has a table of them "
                      "(button_icons.toml): original (Xbox), playstation, keyboard (the bound "
                      "keys) or auto (follows the device last used). Can change while the game "
                      "runs")
    .allowed({"original", "playstation", "keyboard", "auto"});

namespace rex::input {

namespace {

// The settings and the device change on other threads than the renderer's; the
// two values it reads are atomic.
std::mutex icons_mutex;
bool icons_started = false;
std::string icons_setting;
std::filesystem::path icons_folder;
std::atomic<ButtonIconSet> icons_device{ButtonIconSet::kOriginal};
std::atomic<ButtonIconSet> icons_set{ButtonIconSet::kOriginal};
std::atomic<uint32_t> icons_generation{1};

void BumpGeneration() {
  icons_generation.fetch_add(1, std::memory_order_acq_rel);
}

void UpdateSetLocked() {
  if (!icons_started) {
    return;
  }
  const ButtonIconSet set =
      SelectButtonIconSet(icons_setting, icons_device.load(std::memory_order_relaxed));
  if (set == icons_set.load(std::memory_order_relaxed)) {
    return;
  }
  icons_set.store(set, std::memory_order_release);
  BumpGeneration();
}

std::string_view Trim(std::string_view text) {
  const size_t first = text.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return {};
  }
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

}  // namespace

ButtonIconSet SelectButtonIconSet(std::string_view setting, ButtonIconSet last_used) {
  if (setting == "playstation") {
    return ButtonIconSet::kPlayStation;
  }
  if (setting == "keyboard") {
    return ButtonIconSet::kKeyboard;
  }
  return setting == "auto" ? last_used : ButtonIconSet::kOriginal;
}

void StartButtonIcons() {
  static std::once_flag once;
  std::call_once(once, [] {
    // The callbacks don't read settings, and none is read below under
    // icons_mutex: the settings have a lock of their own.
    rex::cvar::RegisterChangeCallback("button_icons", [](std::string_view, std::string_view value) {
      std::lock_guard lock(icons_mutex);
      icons_setting = std::string(value);
      UpdateSetLocked();
    });
    for (const std::string& name : rex::cvar::ListFlagsByCategory("Input/Keybinds/Controller")) {
      rex::cvar::RegisterChangeCallback(name, [](std::string_view, std::string_view) {
        if (GetButtonIconSet() == ButtonIconSet::kKeyboard) {
          BumpGeneration();
        }
      });
    }
    std::string setting = rex::cvar::GetFlagByName("button_icons");
    std::lock_guard lock(icons_mutex);
    // Unless a change has just stored a newer one.
    if (icons_setting.empty()) {
      icons_setting = std::move(setting);
    }
    icons_started = true;
    UpdateSetLocked();
  });
}

void SetButtonIconFolder(const std::filesystem::path& folder) {
  std::lock_guard lock(icons_mutex);
  icons_folder = folder;
}

std::filesystem::path GetButtonIconTablePath() {
  std::lock_guard lock(icons_mutex);
  return (icons_folder.empty() ? rex::filesystem::GetExecutableFolder() : icons_folder) /
         "button_icons.toml";
}

ButtonIconSet GetButtonIconSet() {
  return icons_set.load(std::memory_order_acquire);
}

uint32_t GetButtonIconGeneration() {
  return icons_generation.load(std::memory_order_acquire);
}

void NoteButtonIconDevice(ButtonIconSet set) {
  // Every poll of a pad in use comes here: nothing but a load unless it changed.
  if (icons_device.load(std::memory_order_relaxed) == set) {
    return;
  }
  std::lock_guard lock(icons_mutex);
  icons_device.store(set, std::memory_order_relaxed);
  UpdateSetLocked();
}

std::string FirstKey(std::string_view bind) {
  while (!bind.empty()) {
    const size_t comma = bind.find(',');
    const std::string_view key = Trim(bind.substr(0, comma));
    bind = comma == std::string_view::npos ? std::string_view() : bind.substr(comma + 1);
    const size_t plus = key.rfind('+');
    const std::string_view last = Trim(plus == std::string_view::npos ? key : key.substr(plus + 1));
    // A name the driver doesn't know binds nothing.
    if (!last.empty() && rex::ui::ParseVirtualKey(last) != rex::ui::VirtualKey::kNone) {
      return std::string(key);
    }
  }
  return {};
}

std::string GetButtonKey(std::string_view button) {
  return FirstKey(rex::cvar::GetFlagByName("keybind_" + std::string(button)));
}

}  // namespace rex::input
