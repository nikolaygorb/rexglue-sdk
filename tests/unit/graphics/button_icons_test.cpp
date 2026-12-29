/**
 * @file        graphics/button_icons_test.cpp
 * @brief       Tests the button icon table, the textures made with it and the
 *              block codec under them
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/pipeline/texture/block_codec.h>
#include <rex/graphics/pipeline/texture/button_icons.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/keybinds.h>

using namespace rex::graphics;
using rex::input::ButtonIconSet;
using xenos::TextureFormat;

namespace {

constexpr uint32_t kSize = 64;

std::string SheetText(TextureFormat format, const std::string& extra, const std::string& cells) {
  return "[[sheet]]\nkey = \"0123456789ABCDEF\"\nsize = [64, 64]\nformat = " +
         std::to_string(uint32_t(format)) + "\n" + extra + "\ncells = [" + cells + "]\n";
}

button_icons::Table ParsedTable(const std::string& text) {
  button_icons::Table table;
  std::string error;
  INFO(text);
  const bool parsed = table.Parse(text, error);
  INFO(error);
  REQUIRE(parsed);
  return table;
}

bool Refused(const std::string& text) {
  button_icons::Table table;
  std::string error;
  return !table.Parse(text, error) && !error.empty() && table.sheets().empty();
}

// A guest texture with an opaque gradient.
std::vector<uint8_t> GuestTexture(TextureFormat format) {
  std::vector<uint8_t> texels(kSize * kSize * 4);
  for (uint32_t i = 0; i < kSize * kSize; ++i) {
    texels[i * 4] = uint8_t(i % kSize * 4);
    texels[i * 4 + 1] = uint8_t(i / kSize * 4);
    texels[i * 4 + 2] = 90;
    texels[i * 4 + 3] = 255;
  }
  std::vector<uint8_t> data(block_codec::GetLevelSize(format, kSize, kSize));
  block_codec::Encode(format, kSize, kSize, texels.data(), data.data());
  return data;
}

std::vector<uint8_t> LevelTexels(const texture_replacement::Image& image, size_t level) {
  std::vector<uint8_t> texels;
  REQUIRE(block_codec::Decode(
      image.format, image.levels[level].width, image.levels[level].height, image.level_data(level),
      size_t(image.levels[level].row_bytes) * image.levels[level].row_count, texels));
  return texels;
}

int LargestDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  REQUIRE(a.size() == b.size());
  int largest = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    largest = std::max(largest, std::abs(int(a[i]) - int(b[i])));
  }
  return largest;
}

std::string NoKey(std::string_view) {
  return {};
}

bool LoadAnyFont(button_icons::Font& font) {
  for (const std::filesystem::path& path : rex::ui::GetOverlayFontPaths()) {
    std::ifstream file(path, std::ios::binary);
    if (font.Load(std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {}))) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("Block codec keeps what its formats can hold", "[graphics][texture][button_icons]") {
  // Two colors of a 5:6:5 palette and alphas every format has.
  std::vector<uint8_t> texels(kSize * kSize * 4);
  for (uint32_t i = 0; i < kSize * kSize; ++i) {
    const bool light = (i / 3 + i / kSize) % 2;
    texels[i * 4] = light ? 255 : 0;
    texels[i * 4 + 1] = light ? 255 : 0;
    texels[i * 4 + 2] = light ? 255 : 132;
    texels[i * 4 + 3] = i % 5 ? 255 : 0;
  }
  for (TextureFormat format : {TextureFormat::k_DXT1, TextureFormat::k_DXT2_3,
                               TextureFormat::k_DXT4_5, TextureFormat::k_8_8_8_8}) {
    INFO("format " << uint32_t(format));
    std::vector<uint8_t> expected = texels;
    if (format == TextureFormat::k_DXT1) {
      // Its transparent texels are black.
      for (size_t i = 0; i < expected.size(); i += 4) {
        if (!expected[i + 3]) {
          expected[i] = expected[i + 1] = expected[i + 2] = 0;
        }
      }
    }
    std::vector<uint8_t> data(block_codec::GetLevelSize(format, kSize, kSize));
    block_codec::Encode(format, kSize, kSize, texels.data(), data.data());
    std::vector<uint8_t> decoded;
    REQUIRE(block_codec::Decode(format, kSize, kSize, data.data(), data.size(), decoded));
    CHECK(LargestDifference(decoded, expected) == 0);
    CHECK_FALSE(block_codec::Decode(format, kSize, kSize, data.data(), data.size() - 1, decoded));
  }
  CHECK_FALSE(block_codec::IsSupported(TextureFormat::k_DXN));
}

TEST_CASE("Block codec decodes the formats' modes", "[graphics][texture][button_icons]") {
  // BC1 with color0 <= color1: the middle color and transparent black.
  const uint8_t bc1[8] = {0x00, 0x00, 0xFF, 0xFF, 0b11100100, 0, 0, 0};
  std::vector<uint8_t> texels;
  REQUIRE(block_codec::Decode(TextureFormat::k_DXT1, 4, 4, bc1, 8, texels));
  CHECK((texels[0] == 0 && texels[3] == 255));
  CHECK((texels[4] == 255 && texels[7] == 255));
  CHECK((texels[8] == 127 && texels[11] == 255));
  CHECK((texels[12] == 0 && texels[15] == 0));
  // The same colors in BC3 have four colors; alpha0 <= alpha1 has 0 and 255.
  const uint8_t bc3[16] = {100,  200,  0b01111110, 0b00000001, 0,          0, 0, 0,
                           0x00, 0x00, 0xFF,       0xFF,       0b11100100, 0, 0, 0};
  REQUIRE(block_codec::Decode(TextureFormat::k_DXT4_5, 4, 4, bc3, 16, texels));
  CHECK(texels[8] == 85);
  CHECK(texels[12] == 170);
  CHECK(texels[3] == 0);     // index 6
  CHECK(texels[7] == 255);   // index 7
  CHECK(texels[11] == 180);  // index 5: (1 * 100 + 4 * 200) / 5
}

TEST_CASE("Block codec follows smooth alpha", "[graphics][texture][button_icons]") {
  std::vector<uint8_t> texels(16 * 4, 0);
  for (uint32_t i = 0; i < 16; ++i) {
    texels[i * 4 + 3] = uint8_t(i * 17);
  }
  uint8_t block[16];
  block_codec::Encode(TextureFormat::k_DXT4_5, 4, 4, texels.data(), block);
  std::vector<uint8_t> decoded;
  REQUIRE(block_codec::Decode(TextureFormat::k_DXT4_5, 4, 4, block, 16, decoded));
  CHECK(LargestDifference(decoded, texels) <= 19);
  // Four bits hold these exactly.
  block_codec::Encode(TextureFormat::k_DXT2_3, 4, 4, texels.data(), block);
  REQUIRE(block_codec::Decode(TextureFormat::k_DXT2_3, 4, 4, block, 16, decoded));
  CHECK(LargestDifference(decoded, texels) == 0);
}

TEST_CASE("A button icon table", "[graphics][texture][button_icons]") {
  const button_icons::Table table = ParsedTable(
      SheetText(TextureFormat::k_DXT4_5, "scale = 4\nink = \"#FF8000\"\nbackground = \"#01020304\"",
                "{ button = \"a\", rect = [0, 0, 32, 32] },"
                "{ button = \"left_trigger\", rect = [32, 32, 32, 32] },"));
  REQUIRE(table.sheets().size() == 1);
  const button_icons::Sheet& sheet = table.sheets()[0];
  CHECK(sheet.key == 0x0123456789ABCDEFull);
  CHECK(sheet.scale == 4);
  CHECK(sheet.ink == button_icons::Color{255, 128, 0, 255});
  CHECK(sheet.background == button_icons::Color{1, 2, 3, 4});
  REQUIRE(sheet.cells.size() == 2);
  CHECK(sheet.cells[1].button == "left_trigger");
  CHECK(sheet.cells[1].x == 32);

  // Only textures of the table's size and format are worth hashing, and the
  // hash alone isn't enough.
  CHECK(table.MayHave(TextureFormat::k_DXT4_5, 64, 64));
  CHECK_FALSE(table.MayHave(TextureFormat::k_DXT1, 64, 64));
  CHECK_FALSE(table.MayHave(TextureFormat::k_DXT4_5, 64, 32));
  CHECK(table.Find(sheet.key, TextureFormat::k_DXT4_5, 64, 64) == &sheet);
  CHECK_FALSE(table.Find(sheet.key + 1, TextureFormat::k_DXT4_5, 64, 64));
  CHECK_FALSE(table.Find(sheet.key, TextureFormat::k_DXT1, 64, 64));
}

TEST_CASE("A wrong button icon table is refused as a whole", "[graphics][texture][button_icons]") {
  const std::string cell = "{ button = \"a\", rect = [0, 0, 32, 32] }";
  const TextureFormat dxt5 = TextureFormat::k_DXT4_5;
  CHECK(Refused(""));
  CHECK(Refused("[[sheet]"));
  CHECK(Refused("[[sheet]]\nkey = \"12\"\n"));
  CHECK(Refused(SheetText(TextureFormat::k_DXN, "", cell)));
  CHECK(Refused(SheetText(dxt5, "scale = 0", cell)));
  CHECK(Refused(SheetText(dxt5, "scale = 9", cell)));
  CHECK(Refused(SheetText(dxt5, "ink = \"white\"", cell)));
  CHECK(Refused(SheetText(dxt5, "ink = \"#12345G\"", cell)));
  CHECK(Refused(SheetText(dxt5, "background = 5", cell)));
  CHECK(Refused(SheetText(dxt5, "", "")));
  CHECK(Refused(SheetText(dxt5, "", "{ button = \"q\", rect = [0, 0, 32, 32] }")));
  CHECK(Refused(SheetText(dxt5, "", "{ button = \"a\", rect = [40, 0, 32, 32] }")));
  CHECK(Refused(SheetText(dxt5, "", "{ button = \"a\", rect = [0, 0, 0, 32] }")));
  CHECK(Refused(SheetText(dxt5, "", "{ button = \"a\", rect = [-1, 0, 32, 32] }")));
  CHECK(Refused(SheetText(dxt5, "", "{ button = \"a\", rect = [0, 0, 32] }")));
  // One bad sheet after a good one.
  CHECK(Refused(SheetText(dxt5, "", cell) + SheetText(dxt5, "scale = 0", cell)));
}

TEST_CASE("Button icons change their cells and nothing else", "[graphics][texture][button_icons]") {
  const button_icons::Font no_font;
  for (TextureFormat format : {TextureFormat::k_DXT1, TextureFormat::k_DXT2_3,
                               TextureFormat::k_DXT4_5, TextureFormat::k_8_8_8_8}) {
    INFO("format " << uint32_t(format));
    const std::vector<uint8_t> guest = GuestTexture(format);
    const button_icons::Table table =
        ParsedTable(SheetText(format, "", "{ button = \"a\", rect = [16, 16, 32, 32] }"));
    texture_replacement::Image original, icons;
    REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 1,
                                    ButtonIconSet::kOriginal, NoKey, no_font, original));
    REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 1,
                                    ButtonIconSet::kPlayStation, NoKey, no_font, icons));
    CHECK(icons.width == 128);
    CHECK(icons.height == 128);
    // The guest's one level, and one more down to its size.
    REQUIRE(icons.levels.size() == 2);
    CHECK(icons.levels[1].width == 64);
    const std::vector<uint8_t> before = LevelTexels(original, 0), after = LevelTexels(icons, 0);
    size_t outside = 0, inside = 0;
    for (uint32_t y = 0; y < 128; ++y) {
      for (uint32_t x = 0; x < 128; ++x) {
        const size_t i = (size_t(y) * 128 + x) * 4;
        const bool changed = !std::equal(&before[i], &before[i] + 4, &after[i]);
        (x >= 32 && x < 96 && y >= 32 && y < 96 ? inside : outside) += changed;
      }
    }
    CHECK(outside == 0);
    CHECK(inside > 1000);
    // The cell's corners are cleared, its middle has the symbol on its plate.
    CHECK(after[(size_t(32) * 128 + 32) * 4 + 3] == 0);
    CHECK(after[(size_t(64) * 128 + 64) * 4 + 3] == 255);
  }
}

TEST_CASE("Button icon images keep the guest's picture and mip chain",
          "[graphics][texture][button_icons]") {
  const button_icons::Font no_font;
  const TextureFormat format = TextureFormat::k_8_8_8_8;
  const std::vector<uint8_t> guest = GuestTexture(format);
  std::vector<uint8_t> guest_texels;
  REQUIRE(block_codec::Decode(format, kSize, kSize, guest.data(), guest.size(), guest_texels));
  const button_icons::Table table =
      ParsedTable(SheetText(format, "", "{ button = \"a\", rect = [0, 0, 8, 8] }"));
  texture_replacement::Image image;
  REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 7,
                                  ButtonIconSet::kOriginal, NoKey, no_font, image));
  REQUIRE(image.levels.size() == 8);
  CHECK(image.levels[7].width == 1);
  // The level of the guest's size is the guest's picture, up to filtering.
  CHECK(LargestDifference(LevelTexels(image, 1), guest_texels) <= 2);
  // Levels lie one after another and end with the data.
  size_t end = 0;
  for (const texture_replacement::Image::Level& level : image.levels) {
    CHECK(level.offset == end);
    end += size_t(level.row_bytes) * level.row_count;
  }
  CHECK(end == image.data.size());
  // Data shorter than the sheet says.
  CHECK_FALSE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size() - 4, 1,
                                      ButtonIconSet::kPlayStation, NoKey, no_font, image));
}

// A renderer creates textures that aren't whole blocks as plain texels.
TEST_CASE("Button icons of a texture that isn't whole blocks",
          "[graphics][texture][button_icons]") {
  constexpr uint32_t kOdd = 54;
  const button_icons::Font no_font;
  const TextureFormat format = TextureFormat::k_DXT2_3;
  std::vector<uint8_t> texels(kOdd * kOdd * 4);
  for (uint32_t i = 0; i < kOdd * kOdd; ++i) {
    const uint8_t texel[] = {200, 100, 40, 255};
    std::copy_n(texel, 4, &texels[i * 4]);
  }
  std::vector<uint8_t> guest(block_codec::GetLevelSize(format, kOdd, kOdd));
  REQUIRE(guest.size() == 14 * 14 * 16);
  block_codec::Encode(format, kOdd, kOdd, texels.data(), guest.data());
  const button_icons::Table table = ParsedTable(
      "[[sheet]]\nkey = \"0123456789ABCDEF\"\nsize = [54, 54]\nformat = 19\n"
      "cells = [{ button = \"dpad_x\", rect = [27, 0, 27, 54] }]\n");
  texture_replacement::Image blocks, plain;
  REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 1,
                                  ButtonIconSet::kPlayStation, NoKey, no_font, blocks));
  REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 1,
                                  ButtonIconSet::kPlayStation, NoKey, no_font, plain, true));
  CHECK(blocks.format == format);
  CHECK(plain.format == TextureFormat::k_8_8_8_8);
  CHECK(plain.width == 108);
  REQUIRE(plain.levels.size() == blocks.levels.size());
  CHECK(plain.levels[0].row_bytes == 108 * 4);
  CHECK(plain.levels[0].row_count == 108);
  // R, G, B, A, unlike an image for a guest's 32-bit texture; outside the cell
  // the guest's color, up to compression.
  const uint8_t* texel = plain.level_data(0) + (size_t(50) * 108 + 10) * 4;
  CHECK(std::abs(int(texel[0]) - 200) <= 8);
  CHECK(std::abs(int(texel[1]) - 100) <= 8);
  CHECK(std::abs(int(texel[2]) - 40) <= 8);
  CHECK(texel[3] == 255);
  // The cell's corner is cleared in both.
  CHECK(plain.level_data(0)[size_t(107) * 4 + 3] == 0);
  CHECK(LevelTexels(blocks, 0)[size_t(107) * 4 + 3] == 0);
}

TEST_CASE("Every button and every key has an icon of its own",
          "[graphics][texture][button_icons]") {
  button_icons::Font font;
  if (!LoadAnyFont(font)) {
    SKIP("No packaged or system font is installed on this host");
  }
  const TextureFormat format = TextureFormat::k_8_8_8_8;
  const std::vector<uint8_t> guest = GuestTexture(format);
  std::vector<std::pair<std::string, std::vector<uint8_t>>> drawn;
  auto draw = [&](const std::string& name, const std::string& button, ButtonIconSet set,
                  const button_icons::KeyOf& key_of) {
    const button_icons::Table table = ParsedTable(
        SheetText(format, "", "{ button = \"" + button + "\", rect = [16, 16, 32, 32] }"));
    texture_replacement::Image image;
    REQUIRE(button_icons::MakeImage(table.sheets()[0], guest.data(), guest.size(), 1, set, key_of,
                                    font, image));
    std::vector<uint8_t> texels = LevelTexels(image, 0);
    for (const auto& [other, other_texels] : drawn) {
      INFO(name << " and " << other);
      CHECK(texels != other_texels);
    }
    drawn.emplace_back(name, std::move(texels));
  };
  draw("the game's own", "a", ButtonIconSet::kOriginal, NoKey);
  // Nothing on the key: what a label the font lacks would leave.
  draw("an empty key", "a", ButtonIconSet::kKeyboard, [](std::string_view) { return " "; });
  for (std::string_view button : button_icons::Buttons()) {
    draw(std::string(button), std::string(button), ButtonIconSet::kPlayStation, NoKey);
  }
  // Every key name a bind may have (rex/ui/keybinds.h).
  size_t keys = 0;
  for (uint32_t code = 1; code < 256; ++code) {
    const std::string key = rex::ui::VirtualKeyToString(static_cast<rex::ui::VirtualKey>(code));
    if (!key.empty()) {
      ++keys;
      draw(key, "a", ButtonIconSet::kKeyboard, [&](std::string_view) { return key; });
    }
  }
  CHECK(keys > 90);
}

TEST_CASE("Every button's keyboard icon comes from its binds",
          "[graphics][texture][button_icons]") {
  // Each name that isn't a bind of its own asks for binds that are.
  const button_icons::Font no_font;
  const TextureFormat format = TextureFormat::k_8_8_8_8;
  const std::vector<uint8_t> guest = GuestTexture(format);
  for (std::string_view button : button_icons::Buttons()) {
    INFO(button);
    const button_icons::Table table = ParsedTable(SheetText(
        format, "", "{ button = \"" + std::string(button) + "\", rect = [0, 0, 32, 32] }"));
    size_t asked = 0;
    texture_replacement::Image image;
    REQUIRE(button_icons::MakeImage(
        table.sheets()[0], guest.data(), guest.size(), 1, ButtonIconSet::kKeyboard,
        [&](std::string_view name) {
          ++asked;
          CHECK(rex::cvar::GetFlagInfo("keybind_" + std::string(name)) != nullptr);
          return std::string("Up");
        },
        no_font, image));
    CHECK(asked >= 1);
    // Drawn: the corner between the keys is cleared.
    CHECK(LevelTexels(image, 0)[3] == 0);
  }
}

TEST_CASE("Keys are drawn where a button has one", "[graphics][texture][button_icons]") {
  button_icons::Font font;
  if (!LoadAnyFont(font)) {
    SKIP("No packaged or system font is installed on this host");
  }
  const TextureFormat format = TextureFormat::k_8_8_8_8;
  const std::vector<uint8_t> guest = GuestTexture(format);
  const button_icons::Table table = ParsedTable(SheetText(
      format, "ink = \"#FFFFFF\"",
      "{ button = \"a\", rect = [0, 0, 32, 32] }, { button = \"b\", rect = [32, 0, 32, 32] }"));
  auto make = [&](const std::string& key) {
    texture_replacement::Image image;
    REQUIRE(button_icons::MakeImage(
        table.sheets()[0], guest.data(), guest.size(), 1, ButtonIconSet::kKeyboard,
        [&](std::string_view button) { return button == "a" ? key : std::string(); }, font, image));
    return LevelTexels(image, 0);
  };
  const std::vector<uint8_t> none = make("");
  const std::vector<uint8_t> letter = make("W");
  // Without a key the game's icon stays, opaque here.
  CHECK(none[3] == 255);
  CHECK(letter[3] == 0);
  CHECK(std::equal(letter.begin() + 64 * 4, letter.begin() + 128 * 4, none.begin() + 64 * 4));
  // A combination shows both keys.
  CHECK(make("Shift+Up") != make("Up"));
  CHECK(make("Shift+Up") != make("Control+Up"));
}

TEST_CASE("Groups of buttons show the modifiers of their keys",
          "[graphics][texture][button_icons]") {
  button_icons::Font font;
  if (!LoadAnyFont(font)) {
    SKIP("No packaged or system font is installed on this host");
  }
  const TextureFormat format = TextureFormat::k_8_8_8_8;
  const std::vector<uint8_t> guest = GuestTexture(format);
  for (std::string_view button : {"dpad", "dpad_x", "dpad_y"}) {
    INFO(button);
    const button_icons::Table table = ParsedTable(SheetText(
        format, "", "{ button = \"" + std::string(button) + "\", rect = [0, 0, 64, 64] }"));
    // `modifiers` for every direction, `first` for up and left instead.
    auto make = [&](const std::string& modifiers, const std::string& first) {
      texture_replacement::Image image;
      REQUIRE(button_icons::MakeImage(
          table.sheets()[0], guest.data(), guest.size(), 1, ButtonIconSet::kKeyboard,
          [&](std::string_view name) {
            const bool is_first = name == "dpad_up" || name == "dpad_left";
            return (is_first ? first : modifiers) + "W";
          },
          font, image));
      return LevelTexels(image, 0);
    };
    const std::vector<uint8_t> plain = make("", ""), shift = make("Shift+", "Shift+");
    CHECK(plain != shift);
    CHECK(shift != make("Control+", "Control+"));
    CHECK(shift != make("Control+Shift+", "Control+Shift+"));
    // Not the same for all: each key has its own.
    const std::vector<uint8_t> mixed = make("", "Shift+");
    CHECK(mixed != plain);
    CHECK(mixed != shift);
  }
}

TEST_CASE("A broken font file isn't loaded", "[graphics][texture][button_icons]") {
  button_icons::Font font;
  CHECK_FALSE(font.Load({}));
  CHECK_FALSE(font.Load(std::vector<uint8_t>(8, 0)));
  CHECK_FALSE(font.Load(std::vector<uint8_t>(4096, 0x5A)));
}
