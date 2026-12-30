/**
 * @file        ui/vulkan_present_mode_test.cpp
 * @brief       Tests for the choice of the Vulkan presenter's present mode
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/vulkan_present_mode.h>

using rex::ui::GetVulkanPresentMode;
using rex::ui::GetVulkanPresentModeName;
using rex::ui::IsVulkanPresentModeFifo;
using Mode = rex::ui::VulkanPresentMode;
using Settings = rex::ui::VulkanPresentModeSettings;

namespace {

const std::vector<Mode> kAll = {Mode::kFifo, Mode::kFifoRelaxed, Mode::kFifoLatestReady,
                                Mode::kMailbox, Mode::kImmediate};
// Some integrated GPUs on Windows.
const std::vector<Mode> kNoMailbox = {Mode::kFifo, Mode::kImmediate};

bool Tears(Mode mode) {
  return mode == Mode::kImmediate || mode == Mode::kFifoRelaxed;
}

// The settings the titles ship.
Settings TitleSettings() {
  Settings settings;
  settings.fifo_relaxed = false;
  settings.fifo_relaxed_set = true;
  settings.fifo_latest_ready = true;
  return settings;
}

}  // namespace

TEST_CASE("Immediate stays the first choice where the compositor hides tearing",
          "[ui][presenter]") {
  // FIFO instead of it on a GPU without mailbox lost frames (UI thread paint).
  for (const Settings& settings : {Settings(), TitleSettings()}) {
    CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kImmediate);
    CHECK(GetVulkanPresentMode(kNoMailbox, settings) == Mode::kImmediate);
  }
}

TEST_CASE("With vsync where the window may tear, mailbox comes first", "[ui][presenter]") {
  for (Settings settings : {Settings(), TitleSettings()}) {
    settings.avoid_tearing = true;
    const Mode mode = GetVulkanPresentMode(kAll, settings);
    CHECK(mode == Mode::kMailbox);
    // So the thread that made the frame still presents it.
    CHECK_FALSE(IsVulkanPresentModeFifo(mode));
    CHECK(GetVulkanPresentMode(kNoMailbox, settings) == Mode::kFifo);
  }
}

TEST_CASE("Without mailbox, FIFO latest ready goes before FIFO", "[ui][presenter]") {
  Settings settings = TitleSettings();
  settings.avoid_tearing = true;
  const std::vector<Mode> offered = {Mode::kImmediate, Mode::kFifo, Mode::kFifoRelaxed,
                                     Mode::kFifoLatestReady};
  CHECK(GetVulkanPresentMode(offered, settings) == Mode::kFifoLatestReady);
  settings.fifo_latest_ready = false;
  CHECK(GetVulkanPresentMode(offered, settings) == Mode::kFifo);
}

TEST_CASE("A tearing mode the player asked for by name is used with vsync", "[ui][presenter]") {
  Settings settings;
  settings.avoid_tearing = true;
  settings.immediate_set = true;
  CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kImmediate);
  // Set to false: still not used.
  settings.immediate = false;
  CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kMailbox);

  // Each mode on its own.
  settings.mailbox = false;
  CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kFifo);
  settings.fifo_relaxed_set = true;
  CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kFifoRelaxed);
  settings.fifo_relaxed = false;
  CHECK(GetVulkanPresentMode(kAll, settings) == Mode::kFifo);
}

TEST_CASE("The present mode is offered and never tears against the settings", "[ui][presenter]") {
  // Every set of offered modes (FIFO always is) with every set of settings.
  const Mode optional_modes[] = {Mode::kImmediate, Mode::kMailbox, Mode::kFifoRelaxed,
                                 Mode::kFifoLatestReady};
  uint32_t wrong = 0;
  for (uint32_t offered_bits = 0; offered_bits < 16; ++offered_bits) {
    std::vector<Mode> offered = {Mode::kFifo};
    for (uint32_t i = 0; i < 4; ++i) {
      if (offered_bits & (1u << i)) {
        offered.push_back(optional_modes[i]);
      }
    }
    for (uint32_t bits = 0; bits < 256; ++bits) {
      Settings settings;
      settings.present_vsync = bits & 1;
      settings.avoid_tearing = bits & 2;
      settings.immediate = bits & 4;
      settings.immediate_set = bits & 8;
      settings.mailbox = bits & 16;
      settings.fifo_relaxed = bits & 32;
      settings.fifo_relaxed_set = bits & 64;
      settings.fifo_latest_ready = bits & 128;
      const Mode mode = GetVulkanPresentMode(offered, settings);
      const bool is_offered = std::find(offered.begin(), offered.end(), mode) != offered.end();
      const bool allowed = (mode != Mode::kImmediate || settings.immediate) &&
                           (mode != Mode::kMailbox || settings.mailbox) &&
                           (mode != Mode::kFifoRelaxed || settings.fifo_relaxed) &&
                           (mode != Mode::kFifoLatestReady || settings.fifo_latest_ready);
      const bool set =
          mode == Mode::kImmediate ? settings.immediate_set : settings.fifo_relaxed_set;
      const bool tears_wrongly =
          Tears(mode) && (settings.present_vsync || (settings.avoid_tearing && !set));
      wrong += !is_offered || !allowed || tears_wrongly;
    }
  }
  CHECK(wrong == 0);
}

TEST_CASE("Without a list of present modes the choice is FIFO", "[ui][presenter]") {
  // The query failed: only FIFO is certain.
  CHECK(GetVulkanPresentMode({}, Settings()) == Mode::kFifo);
}

TEST_CASE("Present modes are named in the log", "[ui][presenter]") {
  CHECK(std::string(GetVulkanPresentModeName(Mode::kMailbox)) == "mailbox");
  // A mode of a newer extension.
  CHECK(std::string(GetVulkanPresentModeName(Mode(1000111000))) == "other");
  CHECK(IsVulkanPresentModeFifo(Mode::kFifo));
  CHECK(IsVulkanPresentModeFifo(Mode::kFifoRelaxed));
  CHECK(IsVulkanPresentModeFifo(Mode::kFifoLatestReady));
  CHECK_FALSE(IsVulkanPresentModeFifo(Mode::kImmediate));
}
