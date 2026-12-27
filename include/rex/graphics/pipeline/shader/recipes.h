/**
 * @file        graphics/pipeline/shader/recipes.h
 * @brief       How a title's stored shaders come from its own files
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/graphics/pipeline/shader/game_data_unpack.h>

namespace rex::graphics {

// Direct3D writes a vertex declaration into the vertex fetches of a shader the
// title has created, so one shader of the game becomes several for the GPU,
// each stored (`.xsh`) and listed (`.xpso`) under the hash of the result. A
// recipe says how to get such a result without playing: which shader of the
// game, what its fetches become, and where in the game's files it is, if
// known. It holds no code of the game.

// The words of the vertex fetches: indexes of the first of each three, in
// order. ucode: big-endian, as in guest memory.
std::vector<uint32_t> FindVertexFetches(std::span<const uint32_t> ucode);

// What the shader is known by whatever its vertex fetches are: the hash of its
// ucode, for a vertex shader with the words of its fetches zeroed.
uint64_t GetCreatedShaderKey(bool pixel, std::span<const uint32_t> ucode);

struct ShaderRecipe {
  bool pixel = false;
  uint32_t dword_count = 0;
  // Of the result: its identity in the storage.
  uint64_t hash = 0;
  uint64_t key = 0;
  // Three words for each fetch FindVertexFetches gives, as numbers.
  std::vector<uint32_t> fetches;
  // Where the shader is, unpacked; no block: in no file known.
  std::optional<uint32_t> block;
  uint32_t offset = 0;

  // Turns the title's shader into the result; false if it isn't the shader the
  // recipe is for.
  bool Apply(std::span<uint32_t> ucode) const;
};

struct GameDataFile {
  // From the root of the game's files, or kImage.
  std::string path;
  // A file of another size is of another version of the game.
  uint64_t size = 0;

  // The loaded executable: offsets are guest addresses.
  static constexpr std::string_view kImage = "@image";
  bool is_image() const { return path == kImage; }
};

// Parts that follow each other in the file, each packed on its own, unpacked
// one after another.
struct GameDataBlock {
  struct Part {
    uint32_t packed_size;
    uint32_t unpacked_size;
  };
  uint32_t file = 0;
  GameDataPacking packing = GameDataPacking::kRaw;
  uint32_t window_bits = 0;
  uint64_t offset = 0;
  std::vector<Part> parts;
};

// `<title>.recipes` in the shipped shader cache, text, one item a line:
//   rexglue-shader-recipes 1
//   file <size> <path>
//   block <file> <packing> <window bits> <offset> <packed>:<unpacked>[,...]
//   ps <hash> <dwords> [<block> <offset>]
//   vs <hash> <dwords> <key> <fetch words, 8 digits each, or -> [<block> <offset>]
// A shader may have several lines, with its places in different editions of the
// game, whose files of one name differ in size.
// Files and blocks are referred to by their number, from 0. Hashes, keys and
// words are hexadecimal, the rest decimal.
struct ShaderRecipes {
  std::vector<GameDataFile> files;
  std::vector<GameDataBlock> blocks;
  std::vector<ShaderRecipe> shaders;

  // Nothing when anything in it is wrong.
  static std::optional<ShaderRecipes> Parse(std::string_view text);
  // The file; nothing if there is none, or it is wrong (logged).
  static std::optional<ShaderRecipes> Load(const std::filesystem::path& path);
};

}  // namespace rex::graphics
