/**
 * @file        tests/unit/graphics/shader_restore_test.cpp
 * @brief       A title's stored shaders restored from its own files
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include <rex/graphics/pipeline/shader/game_data_unpack.h>
#include <rex/graphics/pipeline/shader/recipes.h>
#include <rex/graphics/pipeline/shader/restore.h>
#include <rex/graphics/pipeline/shader/storage_seed.h>
#include <rex/graphics/title_shader.h>
#include <rex/hash.h>
#include <rex/types.h>

using namespace rex::graphics;

namespace {

using Bytes = std::vector<uint8_t>;
using Words = std::vector<uint32_t>;

Bytes Text(std::string_view text) {
  return Bytes(text.begin(), text.end());
}

// Guest words, from numbers.
Words Guest(Words words) {
  for (uint32_t& word : words) {
    word = rex::byte_swap(word);
  }
  return words;
}

uint64_t Hash(const Words& ucode) {
  return XXH3_64bits(ucode.data(), ucode.size() * 4);
}

bool Unpack(GameDataPacking packing, const Bytes& packed, std::string_view expected,
            uint32_t window_bits = 0) {
  Bytes out(expected.size());
  return UnpackGameData(packing, window_bits, packed, out) && out == Text(expected);
}

// One exec of a vertex fetch, an ALU instruction whose first word also ends in
// zeros, and a texture fetch, at instructions 1 to 3.
Words VertexShader(uint32_t fetch_word) {
  constexpr uint32_t kExecEnd = 2u << 28;
  return Guest({0x1u | 3u << 12 | (0b01u | 0b01u << 4) << 16, kExecEnd >> 16, 0,
                0x00001000, fetch_word, 0x5,  //
                0x00000020, 0x111, 0x222,     //
                0x00000001, 0x333, 0x444});
}

std::string Hex(const Words& numbers) {
  std::string out;
  for (uint32_t number : numbers) {
    out += fmt::format("{:08x}", number);
  }
  return out;
}

}  // namespace

TEST_CASE("Game data: raw and LZ4 blocks", "[graphics][shader_restore]") {
  CHECK(Unpack(GameDataPacking::kRaw, Text("abc"), "abc"));
  CHECK_FALSE(Unpack(GameDataPacking::kRaw, Text("abc"), "ab"));

  // "ab", then 10 bytes from 2 back (over what they make), then "xy".
  const Bytes lz4 = {0x26, 'a', 'b', 2, 0, 0x20, 'x', 'y'};
  CHECK(Unpack(GameDataPacking::kLz4, lz4, "ababababababxy"));
  // Another size than it has, a cut end, a match before the beginning.
  CHECK_FALSE(Unpack(GameDataPacking::kLz4, lz4, "ababababababx"));
  CHECK_FALSE(Unpack(GameDataPacking::kLz4, {0x26, 'a', 'b', 2}, "ababababababxy"));
  CHECK_FALSE(Unpack(GameDataPacking::kLz4, {0x20, 'a', 'b', 3, 0}, "ababab"));
  // Lengths of 15 and more go on in the next bytes.
  Bytes long_literals = {0xF0, 5};
  long_literals.insert(long_literals.end(), 20, 'z');
  CHECK(Unpack(GameDataPacking::kLz4, long_literals, std::string(20, 'z')));
}

TEST_CASE("Game data: LZSS with a window of spaces", "[graphics][shader_restore]") {
  // "abc", then 6 bytes from its beginning, then 3 spaces from before it.
  const Bytes packed = {0b00000111, 'a', 'b', 'c', 0xEE, 0xF3, 0x00, 0x00};
  CHECK(Unpack(GameDataPacking::kLzss, packed, "abcabcabc   "));
  // The output may end earlier, inside a match; the input may not.
  CHECK(Unpack(GameDataPacking::kLzss, packed, "abcab"));
  CHECK_FALSE(Unpack(GameDataPacking::kLzss, packed, "abcabcabc    "));
}

TEST_CASE("Game data: LZO1X", "[graphics][shader_restore]") {
  const Bytes packed = {17 + 2,          'a', 'b',            // Literals at the beginning.
                        1 << 2,          0,                   // 2 bytes from 2 back.
                        4 - 3,           'w', 'x', 'y', 'z',  // Literals.
                        64 | 3 << 2 | 1, 0,   'q',            // 3 from 4 back, then a literal.
                        32 | 1,          0,   0,              // 3 from 1 back, over what they make.
                        16 | 1,          0,   0};             // The end.
  constexpr std::string_view kExpected = "ababwxyzwxyqqqq";
  CHECK(Unpack(GameDataPacking::kLzo, packed, kExpected));
  CHECK_FALSE(Unpack(GameDataPacking::kLzo, packed, "ababwxyzwxyqqq"));
  CHECK_FALSE(Unpack(GameDataPacking::kLzo, packed, "ababwxyzwxyqqqqq"));
  // Cut anywhere, or with something after the end.
  for (size_t size = 1; size < packed.size(); ++size) {
    CHECK_FALSE(
        Unpack(GameDataPacking::kLzo, Bytes(packed.begin(), packed.begin() + size), kExpected));
  }
  Bytes longer = packed;
  longer.push_back(0);
  CHECK_FALSE(Unpack(GameDataPacking::kLzo, longer, kExpected));
  // A match before the beginning.
  CHECK_FALSE(Unpack(GameDataPacking::kLzo, {17 + 2, 'a', 'b', 2 << 2, 0, 16 | 1, 0, 0}, "abab"));
}

TEST_CASE("Game data: LZO1X with long runs and far matches", "[graphics][shader_restore]") {
  // 3 + 15 + 64 * 255 + 162 literals.
  constexpr size_t kLiterals = 16500;
  std::string expected;
  for (size_t i = 0; i < kLiterals; ++i) {
    expected += char(i % 251);
  }
  Bytes packed(1 + 64, 0);
  packed.push_back(162);
  packed.insert(packed.end(), expected.begin(), expected.end());
  auto match = [&](size_t distance, size_t count, const Bytes& code) {
    packed.insert(packed.end(), code.begin(), code.end());
    for (; count; --count) {
      expected += expected[expected.size() - distance];
    }
  };
  // Right after a run: 2049 and what the code has.
  match(2049 + (12 << 2) + 3, 3, {3 << 2, 12});
  match(16384 + 100, 3, {16 | 1, 100 << 2 & 0xFF, 100 >> 6});
  match(16384 + 9, 7 + 5 + 2, {16, 5, 9 << 2, 0});
  match(1, 31 + 255 + 10 + 2, {32, 0, 10, 0, 0});
  packed.insert(packed.end(), {16 | 1, 0, 0});
  CHECK(Unpack(GameDataPacking::kLzo, packed, expected));
  // Farther than what there is.
  CHECK_FALSE(Unpack(GameDataPacking::kLzo, {17 + 3, 'a', 'b', 'c', 16 | 8 | 1, 0, 0, 16 | 1, 0, 0},
                     "abcabc"));
}

TEST_CASE("Game data: zlib", "[graphics][shader_restore]") {
  // A stored block; its checksum isn't looked at.
  const Bytes packed = {0x78, 0x01, 0x01, 3, 0, 0xFC, 0xFF, 'a', 'b', 'c', 0, 0, 0, 0};
  CHECK(Unpack(GameDataPacking::kZlib, packed, "abc"));
  CHECK_FALSE(Unpack(GameDataPacking::kZlib, packed, "abcd"));
  CHECK_FALSE(Unpack(GameDataPacking::kZlib, Text("nothing of the kind"), "abc"));
}

TEST_CASE("Game data: damaged LZX is refused", "[graphics][shader_restore]") {
  CHECK_FALSE(Unpack(GameDataPacking::kLzx, {0x00}, "abc", 17));
  CHECK_FALSE(Unpack(GameDataPacking::kLzx, {0xFF, 0, 3, 0, 9, 1}, "abc", 17));
  CHECK_FALSE(Unpack(GameDataPacking::kLzx, {0xFF, 0, 3, 0, 1, 1}, "abc", 40));
}

TEST_CASE("Shader recipes: only vertex fetches are found", "[graphics][shader_restore]") {
  CHECK(FindVertexFetches(VertexShader(0x1234)) == Words{3});
  CHECK(FindVertexFetches({}).empty());
  // An exec beyond the end.
  CHECK(FindVertexFetches(Guest({0xFFFu | 7u << 12 | 0xFFFu << 16, 0x2000, 0})).empty());
}

TEST_CASE("Shader recipes: a declaration written into a shader", "[graphics][shader_restore]") {
  const Words created = VertexShader(0), drawn = VertexShader(0xABCD);
  CHECK(Hash(created) != Hash(drawn));
  CHECK(GetCreatedShaderKey(false, created) == GetCreatedShaderKey(false, drawn));
  CHECK(GetCreatedShaderKey(true, created) == Hash(created));

  ShaderRecipe recipe;
  recipe.dword_count = uint32_t(drawn.size());
  recipe.hash = Hash(drawn);
  recipe.fetches = {0x00001000, 0xABCD, 0x5};
  Words ucode = created;
  CHECK(recipe.Apply(ucode));
  CHECK(ucode == drawn);

  Words other = created;
  other.back() ^= 1;
  CHECK_FALSE(recipe.Apply(other));
  Words shorter(created.begin(), created.end() - 3);
  CHECK_FALSE(recipe.Apply(shorter));
  recipe.fetches.resize(6);
  ucode = created;
  CHECK_FALSE(recipe.Apply(ucode));
}

TEST_CASE("Shader recipes: the file", "[graphics][shader_restore]") {
  const std::string text =
      "rexglue-shader-recipes 1\n"
      "file 100 data\\with space.pkg\r\n"
      "file 0 @image\n"
      "block 0 lzx 17 32 10:20,5:6\n"
      "ps 00000000000000ab 3 0 12\n"
      "vs 0000000000000001 12 0000000000000002 0000100000000abc00000005 0 4\n"
      "vs 0000000000000003 12 0000000000000002 -\n";
  const auto recipes = ShaderRecipes::Parse(text);
  REQUIRE(recipes);
  REQUIRE(recipes->files.size() == 2);
  CHECK(recipes->files[0].path == "data\\with space.pkg");
  CHECK(recipes->files[0].size == 100);
  CHECK(recipes->files[1].is_image());
  REQUIRE(recipes->blocks.size() == 1);
  CHECK(recipes->blocks[0].packing == GameDataPacking::kLzx);
  CHECK(recipes->blocks[0].window_bits == 17);
  CHECK(recipes->blocks[0].offset == 32);
  REQUIRE(recipes->blocks[0].parts.size() == 2);
  CHECK(recipes->blocks[0].parts[1].unpacked_size == 6);
  REQUIRE(recipes->shaders.size() == 3);
  CHECK(recipes->shaders[0].pixel);
  CHECK(recipes->shaders[0].key == 0xAB);
  CHECK(recipes->shaders[0].offset == 12);
  CHECK(recipes->shaders[1].fetches == Words{0x1000, 0xABC, 5});
  CHECK_FALSE(recipes->shaders[2].block);

  const std::string header = "rexglue-shader-recipes 1\n";
  CHECK(ShaderRecipes::Parse(header));
  for (const char* wrong :
       {"", "rexglue-shader-recipes 2\n", "file 1 a\n"}) {
    CHECK_FALSE(ShaderRecipes::Parse(wrong));
  }
  for (const char* wrong :
       {"what 1\n", "file x a\n", "file 1\n", "block 0 raw 0 0 1:1\n",
        "file 1 a\nblock 0 zip 0 0 1:1\n", "file 1 a\nblock 0 raw 0 0 1\n",
        "file 1 a\nblock 0 raw 0 0 \n", "file 1 a\nblock 0 raw 0 0 1:4294967295\n",
        "ps 1 0\n", "ps 1 3 0 0\n", "ps 1 99999999\n", "vs 1 3 2 123\n", "vs 1 3\n"}) {
    CHECK_FALSE(ShaderRecipes::Parse(header + wrong));
  }
}

TEST_CASE("Shaders restored from the game's files", "[graphics][shader_restore]") {
  const Words pixel = Guest({1, 2, 3, 4, 5, 6});
  const Words created = VertexShader(0), drawn = VertexShader(0xABCD);
  Bytes data(5, 0xEE);
  const auto append = [&](const Words& ucode) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(ucode.data());
    data.insert(data.end(), bytes, bytes + ucode.size() * 4);
  };
  append(pixel);
  append(created);
  const size_t vertex_offset = 5 + pixel.size() * 4;

  // In two parts, as a package in chunks: the vertex shader is over their end.
  const size_t first = vertex_offset + 7;
  std::string text = "rexglue-shader-recipes 1\nfile 999 game.pkg\nfile 1 gone.pkg\n";
  text += fmt::format("block 0 raw 0 0 {}:{},{}:{}\nblock 1 raw 0 0 24:24\n", first, first,
                      data.size() - first, data.size() - first);
  text += fmt::format("ps {:016x} 6 0 5\n", Hash(pixel));
  text += fmt::format("vs {:016x} 12 {:016x} {} 0 {}\n", Hash(drawn),
                      GetCreatedShaderKey(false, drawn), Hex({0x1000, 0xABCD, 5}), vertex_offset);
  text += "ps 0000000000000077 6 0 5\n";  // Something else is there now.
  text += "ps 0000000000000078 6 1 0\n";  // The file is missing.
  text += fmt::format("vs 0000000000000079 12 {:016x} -\n", GetCreatedShaderKey(false, drawn));
  const auto recipes = ShaderRecipes::Parse(text);
  REQUIRE(recipes);

  std::atomic<int> reads{0};
  const GameDataReader read = [&](const GameDataFile& file, uint64_t offset,
                                  std::span<uint8_t> out) {
    ++reads;
    if (file.path != "game.pkg" || offset + out.size() > data.size()) {
      return false;
    }
    std::copy_n(data.begin() + offset, out.size(), out.begin());
    return true;
  };
  const RestoredShaders shaders = RestoreShaders(*recipes, {}, read);
  CHECK(shaders.restored == 2);
  CHECK(shaders.failed == 2);

  // They are records of the storage.
  const uint8_t header[] = {'X', 'E', 'S', 'H', 0x20, 0x20, 0x12, 0x19};
  const StorageFormat format{header, 0};
  Bytes file(std::begin(header), std::end(header));
  file.insert(file.end(), shaders.records.begin(), shaders.records.end());
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "rexglue_shader_restore_test.xsh";
  std::filesystem::remove(path);
  CHECK(ReadStorageHashes(path, format).empty());
  CHECK(SeedStorageBytes(file, path, format).added == 2);
  const std::unordered_set<uint64_t> stored = ReadStorageHashes(path, format);
  CHECK(stored == std::unordered_set<uint64_t>{Hash(pixel), Hash(drawn)});
  CHECK(SeedStorageBytes(file, path, format).result == SeedResult::kUpToDate);
  std::filesystem::remove(path);

  // What is stored isn't looked for.
  reads = 0;
  std::unordered_set<uint64_t> all = stored;
  all.insert({0x77, 0x78});
  CHECK(RestoreShaders(*recipes, all, read).records.empty());
  CHECK(reads == 0);
}

TEST_CASE("Shaders restored from any edition of a game", "[graphics][shader_restore]") {
  const Words pixel = Guest({1, 2, 3, 4, 5, 6}), other = Guest({7, 8, 9});
  // The same file, with the shader elsewhere in each edition.
  const auto recipes = ShaderRecipes::Parse(fmt::format(
      "rexglue-shader-recipes 1\nfile 40 game.pkg\nfile 50 game.pkg\n"
      "block 0 raw 0 0 40:40\nblock 1 raw 0 0 50:50\n"
      "ps {0:016x} 6 0 4\nps {0:016x} 6 1 20\nps {1:016x} 3 1 0\n",
      Hash(pixel), Hash(other)));
  REQUIRE(recipes);
  const auto restore = [&](uint64_t size, size_t offset) {
    return RestoreShaders(*recipes, {},
                          [&, size, offset](const GameDataFile& file, uint64_t,
                                            std::span<uint8_t> out) {
                            if (file.size != size) {
                              return false;
                            }
                            std::memcpy(&out[offset], pixel.data(), pixel.size() * 4);
                            return true;
                          });
  };
  for (const auto& [size, offset] : {std::pair<uint64_t, size_t>{40, 4}, {50, 20}}) {
    const RestoredShaders shaders = restore(size, offset);
    CHECK(shaders.restored == 1);
    CHECK(shaders.failed == 1);  // `other`, in neither.
    CHECK(shaders.records.size() == 12 + 24);
  }
  CHECK(restore(60, 0).failed == 2);
}

TEST_CASE("Shaders in a title's container", "[graphics][shader_restore]") {
  // The shader is after 0x10 bytes of the microcode.
  Words header = {0x102A1101, 0x30, 0x40, 0, 0, 0, 0x24, 0, 0, 0x10, 0x30, 0};
  auto shaders = title::FindContainedShaders(Guest(header));
  REQUIRE(shaders[0]);
  CHECK_FALSE(shaders[0]->pixel);
  CHECK(shaders[0]->offset == 0x10);
  CHECK(shaders[0]->size == 0x30);
  CHECK_FALSE(shaders[1]);

  header[0] = 0x102A1121;
  header[8] = 0x24;
  CHECK(title::FindContainedShaders(Guest(header))[1]);
  header[0] = 0x102A1100;
  CHECK(title::FindContainedShaders(Guest(header))[0]->pixel);
  // Out of the microcode, out of the header, not a container.
  header[10] = 0x3C;
  CHECK_FALSE(title::FindContainedShaders(Guest(header))[0]);
  header[6] = 0x2C;
  CHECK_FALSE(title::FindContainedShaders(Guest(header))[0]);
  header[0] = 0x12345678;
  CHECK_FALSE(title::FindContainedShaders(Guest(header))[0]);
  CHECK_FALSE(title::FindContainedShaders({})[0]);

  // The registers set with a pixel shader, where its part of the header has
  // them all.
  const Words pixel = {0x102A1100, 0x40, 0x30, 0,       0,     0, 0x24, 0,
                       0,          0,    0x30, 0x40003, 0x200, 0, 0,    0x7};
  auto with_registers = title::FindContainedShaders(Guest(pixel));
  REQUIRE(with_registers[0]);
  REQUIRE(with_registers[0]->pixel_registers);
  CHECK(with_registers[0]->pixel_registers->sq_program_cntl == 0x40003);
  CHECK(with_registers[0]->pixel_registers->sq_context_misc == 0x200);
  CHECK(with_registers[0]->pixel_registers->sq_interpolator_cntl == 0x7);
  Words vertex = pixel;
  vertex[0] = 0x102A1101;
  with_registers = title::FindContainedShaders(Guest(vertex));
  REQUIRE(with_registers[0]);
  CHECK_FALSE(with_registers[0]->pixel_registers);
  with_registers = title::FindContainedShaders(Guest(Words(pixel.begin(), pixel.end() - 1)));
  REQUIRE(with_registers[0]);
  CHECK_FALSE(with_registers[0]->pixel_registers);

  // The older container is the shader alone.
  const auto old = title::FindContainedShaders(Guest({0x102A0E00, 0x24, 0x30, 0, 0, 0, 0, 0, 0}));
  REQUIRE(old[0]);
  CHECK(old[0]->pixel);
  CHECK(old[0]->offset == 0);
  CHECK(old[0]->size == 0x30);
  // Its part is at the sum of two words, with fewer fields.
  const auto old_registers = title::FindContainedShaders(
      Guest({0x102A0E00, 0x44, 0x30, 0, 0x20, 0x8, 0, 0, 0, 0, 0x3, 0x500, 0, 0, 0, 0, 0x1F}));
  REQUIRE(old_registers[0]);
  REQUIRE(old_registers[0]->pixel_registers);
  CHECK(old_registers[0]->pixel_registers->sq_program_cntl == 0x3);
  CHECK(old_registers[0]->pixel_registers->sq_context_misc == 0x500);
  CHECK(old_registers[0]->pixel_registers->sq_interpolator_cntl == 0x1F);
  // Out of the header.
  const auto damaged = title::FindContainedShaders(
      Guest({0x102A0E00, 0x24, 0x30, 0, 0xFFFFFFFC, 0xFFFFFFFC, 0, 0, 0}));
  REQUIRE(damaged[0]);
  CHECK_FALSE(damaged[0]->pixel_registers);
}
