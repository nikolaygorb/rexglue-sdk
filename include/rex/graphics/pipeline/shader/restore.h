/**
 * @file        graphics/pipeline/shader/restore.h
 * @brief       Restoring a title's stored shaders from its own files
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <unordered_set>
#include <vector>

#include <rex/graphics/pipeline/shader/recipes.h>
#include <rex/graphics/pipeline/shader/storage_seed.h>

namespace rex::graphics {

// Fills the span from the file at the offset; false when it can't, or the file
// isn't the one described. Called from several threads at once.
using GameDataReader = std::function<bool(const GameDataFile&, uint64_t, std::span<uint8_t>)>;

struct RestoredShaders {
  // Shader records of the storage (`.xsh`), one after another.
  std::vector<uint8_t> records;
  size_t restored = 0;
  // Not stored and with known places, but found in none: another version of the
  // game, or a missing file.
  size_t failed = 0;
};

// The shaders of `recipes` that are not in `stored` and have a known place.
// Each is checked by its hash.
RestoredShaders RestoreShaders(const ShaderRecipes& recipes,
                               const std::unordered_set<uint64_t>& stored,
                               const GameDataReader& read);

// Adds the shaders the player's storage file `user_file` (`<title>.xsh`) lacks,
// by the shipped `<title>.recipes`, from the running title's files, so that
// the shipped pipelines that need them are made before the title starts. Reads
// nothing when none is missing. Logs what it did.
void RestoreShadersFromGame(const std::filesystem::path& user_file, const StorageFormat& format);

}  // namespace rex::graphics
