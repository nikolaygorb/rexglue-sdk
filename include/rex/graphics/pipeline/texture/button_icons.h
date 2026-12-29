/**
 * @file        rex/graphics/pipeline/texture/button_icons.h
 *
 * @brief       Button icons: PlayStation symbols or the bound keys drawn into
 *              the game's own icon textures (rex/input/button_icons.h says
 *              which).
 *
 * A title ships a table, `button_icons.toml` beside its settings file, of the
 * textures that hold button icons and where in them each icon is:
 *
 *     [[sheet]]
 *     key = "0123456789abcdef"   # as in a texture dump's index.tsv
 *     size = [256, 256]
 *     format = 20
 *     cells = [
 *       { button = "a", rect = [0, 0, 26, 26] },
 *       { button = "left_trigger", rect = [26, 0, 26, 26] },
 *     ]
 *     # Optional:
 *     scale = 2                  # how much larger the made texture is, 1 to 8
 *     ink = "#FFFFFF"            # draw outlines in one color (a tinted font)
 *     background = "#202020"     # what a cell is cleared to; transparent if absent
 *
 * `button` is what follows `keybind_` in the settings (a, left_shoulder,
 * dpad_up, lstick_press, guide...), or `dpad`, `lstick`, `rstick` as a whole,
 * or with `_x` / `_y` for left and right / up and down (Buttons). The
 * rest of the texture stays the game's; no picture ships with a title or the
 * SDK. The texture cache asks for the image when it creates a texture whose
 * guest data the table has (TextureCache::TryCreateButtonIcons) and asks again
 * when the set or a key changes.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/graphics/pipeline/texture/replacement.h>
#include <rex/graphics/xenos.h>
#include <rex/input/button_icons.h>

namespace rex::graphics::button_icons {

// Every name a cell's `button` may have.
std::span<const std::string_view> Buttons();

using Color = std::array<uint8_t, 4>;  // R, G, B, A

struct Cell {
  std::string button;
  // In the guest texture's texels, inside it.
  uint32_t x = 0, y = 0, width = 0, height = 0;
};

struct Sheet {
  uint64_t key = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  xenos::TextureFormat format = xenos::TextureFormat::k_DXT4_5;
  uint32_t scale = 2;
  std::optional<Color> ink;
  std::optional<Color> background;
  std::vector<Cell> cells;
};

class Table {
 public:
  // False, with the reason, if any part of the text is wrong: a table is made
  // by the title's developer, who should see it.
  bool Parse(std::string_view text, std::string& error_out);
  // Whether a texture of this size and format may be in the table: only those
  // are worth hashing.
  bool MayHave(xenos::TextureFormat format, uint32_t width, uint32_t height) const;
  const Sheet* Find(uint64_t key, xenos::TextureFormat format, uint32_t width,
                    uint32_t height) const;
  const std::vector<Sheet>& sheets() const { return sheets_; }

 private:
  std::vector<Sheet> sheets_;
};

// A TrueType font for the letters on keys and shoulder buttons.
class Font {
 public:
  Font();
  ~Font();
  bool Load(std::vector<uint8_t> file);
  // Draws `text` in one line as large as fits the box, its capitals in the
  // middle.
  // `blend(x, y, coverage 0..1)` gets the texels.
  void Draw(std::string_view text, float x, float y, float width, float height,
            const std::function<void(int, int, float)>& blend) const;

 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

// The key bound to a button (input::GetButtonKey).
using KeyOf = std::function<std::string(std::string_view button)>;

// The guest's base level (rows of blocks, as texture_replacement::ComputeKey
// gathers it) enlarged, with the sheet's cells redrawn in `set` and mip levels
// down to the guest's smallest. A button without a key keeps the game's icon.
// The image is in the sheet's format, or, `decompressed`, R, G, B, A texels.
// False if the data doesn't fit the sheet.
bool MakeImage(const Sheet& sheet, const uint8_t* guest, size_t guest_size,
               uint32_t guest_level_count, input::ButtonIconSet set, const KeyOf& key_of,
               const Font& font, texture_replacement::Image& image_out, bool decompressed = false);

// The title's table with a font for it, read the first time; nullptr if there
// is none (or it can't be used: logged once).
struct Source {
  Table table;
  Font font;
};
const Source* GetSource();

}  // namespace rex::graphics::button_icons
