/**
 * @file        launcher/manifest_test.cpp
 * @brief       The SDK's common launcher rows, parsed as shipped
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "launcher/launcher_manifest.h"

namespace {

struct LauncherDir {
  std::filesystem::path root;
  LauncherDir() {
    static std::atomic<unsigned> next{0};
    root = std::filesystem::temp_directory_path() /
           ("rex-launcher-manifest-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
            std::to_string(next++));
    std::filesystem::create_directories(root);
    std::filesystem::copy_file(REX_LAUNCHER_COMMON_TOML, root / "common.toml");
    std::ofstream(root / "launcher.toml", std::ios::binary) << "[game]\nname = \"Test\"\n";
  }
  ~LauncherDir() {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
};

const rex::launcher::Row* FindRow(const rex::launcher::Manifest& manifest, const char* key) {
  for (const rex::launcher::Row& row : manifest.rows) {
    if (row.key == key) {
      return &row;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("launcher Display page ends with the frame queue rows", "[launcher][manifest]") {
  LauncherDir dir;
  rex::launcher::Manifest manifest;
  std::string error;
  REQUIRE(rex::launcher::LoadManifest(dir.root, manifest, error));

  const rex::launcher::Row* vulkan = FindRow(manifest, "vulkan_max_frames_in_flight");
  const rex::launcher::Row* d3d12 = FindRow(manifest, "d3d12_max_frames_in_flight");
  REQUIRE(vulkan);
  REQUIRE(d3d12);
  CHECK(vulkan->page == "Display");
  CHECK(d3d12->page == "Display");
  CHECK(vulkan->backend == "vulkan");
  CHECK(d3d12->backend == "d3d12");

  // After VSync, the last Display rows.
  const rex::launcher::Row* last_display = nullptr;
  const rex::launcher::Row* before_last = nullptr;
  for (const rex::launcher::Row& row : manifest.rows) {
    if (row.page == "Display") {
      before_last = last_display;
      last_display = &row;
    }
  }
  CHECK(before_last == vulkan);
  CHECK(last_display == d3d12);

  // Locked at 2 by any frame generation choice: one shown value for the
  // array of conditions.
  CHECK(vulkan->lock_if.any.size() == 3);
  CHECK(rex::launcher::SameValue(vulkan->lock_value, "2"));
  CHECK_FALSE(d3d12->lock_if.set());
}
