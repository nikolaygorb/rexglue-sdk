/**
 * @file        graphics/pipeline/shader/recipes.cpp
 * @brief       How a title's stored shaders come from its own files
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/pipeline/shader/recipes.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>

#include <rex/graphics/format/ucode.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/string.h>
#include <rex/types.h>

namespace rex::graphics {
namespace {

constexpr std::string_view kHeader = "rexglue-shader-recipes 1";
// What a damaged file may ask for at most.
constexpr uint32_t kMaxShaderDwords = 1u << 16;
constexpr uint64_t kMaxBlockSize = uint64_t(1) << 29;

// Up to the separator, which is dropped with it.
std::string_view Take(std::string_view& text, char separator) {
  const size_t end = text.find(separator);
  std::string_view token = text.substr(0, end);
  text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
  return token;
}

template <typename T>
bool ParseNumber(std::string_view token, T& out, int base = 10) {
  const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), out, base);
  return error == std::errc() && end == token.data() + token.size();
}

bool ParseFile(std::string_view line, ShaderRecipes& recipes) {
  GameDataFile file;
  if (!ParseNumber(Take(line, ' '), file.size) || line.empty()) {
    return false;
  }
  file.path = line;
  recipes.files.push_back(std::move(file));
  return true;
}

bool ParseBlock(std::string_view line, ShaderRecipes& recipes) {
  GameDataBlock block;
  if (!ParseNumber(Take(line, ' '), block.file) || block.file >= recipes.files.size()) {
    return false;
  }
  const auto packing = ParseGameDataPacking(Take(line, ' '));
  if (!packing || !ParseNumber(Take(line, ' '), block.window_bits) ||
      !ParseNumber(Take(line, ' '), block.offset)) {
    return false;
  }
  block.packing = *packing;
  uint64_t packed_size = 0, unpacked_size = 0;
  while (!line.empty()) {
    std::string_view token = Take(line, ',');
    GameDataBlock::Part part;
    if (!ParseNumber(Take(token, ':'), part.packed_size) ||
        !ParseNumber(token, part.unpacked_size)) {
      return false;
    }
    packed_size += part.packed_size;
    unpacked_size += part.unpacked_size;
    block.parts.push_back(part);
  }
  if (block.parts.empty() || packed_size > kMaxBlockSize || unpacked_size > kMaxBlockSize) {
    return false;
  }
  recipes.blocks.push_back(std::move(block));
  return true;
}

bool ParseShader(bool pixel, std::string_view line, ShaderRecipes& recipes) {
  ShaderRecipe shader;
  shader.pixel = pixel;
  if (!ParseNumber(Take(line, ' '), shader.hash, 16) ||
      !ParseNumber(Take(line, ' '), shader.dword_count) || !shader.dword_count ||
      shader.dword_count > kMaxShaderDwords) {
    return false;
  }
  shader.key = shader.hash;
  if (!pixel) {
    if (!ParseNumber(Take(line, ' '), shader.key, 16)) {
      return false;
    }
    std::string_view words = Take(line, ' ');
    if (words != "-") {
      if (words.empty() || words.size() % 24) {
        return false;
      }
      for (size_t i = 0; i < words.size(); i += 8) {
        if (!ParseNumber(words.substr(i, 8), shader.fetches.emplace_back(), 16)) {
          return false;
        }
      }
    }
  }
  if (!line.empty()) {
    uint32_t block;
    if (!ParseNumber(Take(line, ' '), block) || block >= recipes.blocks.size() ||
        !ParseNumber(line, shader.offset)) {
      return false;
    }
    shader.block = block;
  }
  recipes.shaders.push_back(std::move(shader));
  return true;
}

}  // namespace

std::vector<uint32_t> FindVertexFetches(std::span<const uint32_t> ucode) {
  std::vector<uint32_t> fetches;
  const uint32_t instruction_count = uint32_t(ucode.size() / 3);
  // The control flow, two instructions in three words, ends where the first
  // instruction it executes begins.
  uint32_t control_flow_end = instruction_count;
  for (uint32_t i = 0; i < control_flow_end; ++i) {
    uint32_t words[3];
    for (uint32_t j = 0; j < 3; ++j) {
      words[j] = rex::byte_swap(ucode[i * 3 + j]);
    }
    ucode::ControlFlowInstruction pair[2];
    ucode::UnpackControlFlowInstructions(words, pair);
    for (const ucode::ControlFlowInstruction& instruction : pair) {
      if (!ucode::IsControlFlowOpcodeExec(instruction.opcode())) {
        continue;
      }
      const uint32_t address = instruction.exec.address();
      const uint32_t count = instruction.exec.count();
      if (count) {
        control_flow_end = std::min(control_flow_end, address);
      }
      for (uint32_t j = 0; j < count && address + j < instruction_count; ++j) {
        const uint32_t word = (address + j) * 3;
        const bool is_fetch = instruction.exec.sequence() >> (j * 2) & 1;
        if (is_fetch && ucode::FetchOpcode(rex::byte_swap(ucode[word]) & 0x1F) ==
                            ucode::FetchOpcode::kVertexFetch) {
          fetches.push_back(word);
        }
      }
    }
  }
  std::sort(fetches.begin(), fetches.end());
  fetches.erase(std::unique(fetches.begin(), fetches.end()), fetches.end());
  return fetches;
}

uint64_t GetCreatedShaderKey(bool pixel, std::span<const uint32_t> ucode) {
  if (pixel) {
    return XXH3_64bits(ucode.data(), ucode.size_bytes());
  }
  std::vector<uint32_t> words(ucode.begin(), ucode.end());
  for (uint32_t fetch : FindVertexFetches(ucode)) {
    std::fill_n(words.begin() + fetch, 3, 0u);
  }
  return XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
}

bool ShaderRecipe::Apply(std::span<uint32_t> ucode) const {
  if (ucode.size() != dword_count) {
    return false;
  }
  if (!fetches.empty()) {
    const std::vector<uint32_t> places = FindVertexFetches(ucode);
    if (places.size() * 3 != fetches.size()) {
      return false;
    }
    for (size_t i = 0; i < fetches.size(); ++i) {
      ucode[places[i / 3] + i % 3] = rex::byte_swap(fetches[i]);
    }
  }
  return XXH3_64bits(ucode.data(), ucode.size_bytes()) == hash;
}

std::optional<ShaderRecipes> ShaderRecipes::Parse(std::string_view text) {
  ShaderRecipes recipes;
  bool header = false;
  while (!text.empty()) {
    std::string_view line = Take(text, '\n');
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;
    }
    if (!header) {
      if (line != kHeader) {
        return std::nullopt;
      }
      header = true;
      continue;
    }
    const std::string_view kind = Take(line, ' ');
    const bool parsed = kind == "file"    ? ParseFile(line, recipes)
                        : kind == "block" ? ParseBlock(line, recipes)
                        : kind == "ps"    ? ParseShader(true, line, recipes)
                        : kind == "vs"    ? ParseShader(false, line, recipes)
                                          : false;
    if (!parsed) {
      return std::nullopt;
    }
  }
  if (!header) {
    return std::nullopt;
  }
  return recipes;
}

std::optional<ShaderRecipes> ShaderRecipes::Load(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  std::optional<ShaderRecipes> recipes = Parse(text);
  if (!recipes) {
    REXGPU_WARN("Shader recipes: {} is damaged or of another SDK version; not used",
                rex::path_to_utf8(path.filename()));
  }
  return recipes;
}

}  // namespace rex::graphics
