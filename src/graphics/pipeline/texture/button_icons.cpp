/**
 * @file        graphics/pipeline/texture/button_icons.cpp
 * @brief       The button icon table, the symbols and the textures made with
 *              them. See rex/graphics/pipeline/texture/button_icons.h.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/pipeline/texture/button_icons.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>

#include <fmt/format.h>
#include <toml++/toml.hpp>

#include <rex/filesystem.h>
#include <rex/graphics/pipeline/texture/block_codec.h>
#include <rex/logging.h>
#include <rex/ui/imgui_drawer.h>

// ImGui compiles its own copy as static too.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <imstb_truetype.h>
#pragma clang diagnostic pop

namespace rex::graphics::button_icons {

namespace {

// What follows "keybind_" in the settings, then the groups.
constexpr std::string_view kButtons[] = {
    "a",
    "b",
    "x",
    "y",
    "back",
    "start",
    "guide",
    "left_shoulder",
    "right_shoulder",
    "left_trigger",
    "right_trigger",
    "lstick_press",
    "rstick_press",
    "lstick_up",
    "lstick_right",
    "lstick_down",
    "lstick_left",
    "rstick_up",
    "rstick_right",
    "rstick_down",
    "rstick_left",
    "dpad_up",
    "dpad_right",
    "dpad_down",
    "dpad_left",
    "lstick",
    "lstick_x",
    "lstick_y",
    "rstick",
    "rstick_x",
    "rstick_y",
    "dpad",
    "dpad_x",
    "dpad_y",
};
constexpr std::string_view kDirections[] = {"up", "right", "down", "left"};

// The directions a D-pad or stick name means by what follows its '_': bits by
// kDirections. "x" and "y" are pairs, nothing or "press" is none.
uint32_t DirectionsOf(std::string_view action) {
  if (action == "x") {
    return 0b1010;
  }
  if (action == "y") {
    return 0b0101;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    if (action == kDirections[i]) {
      return 1u << i;
    }
  }
  return 0;
}

constexpr uint32_t kMaxScale = 8;
constexpr uint64_t kMaxTableBytes = 1 << 20;

bool ParseColor(std::string_view text, Color& color_out) {
  if ((text.size() != 7 && text.size() != 9) || text.front() != '#') {
    return false;
  }
  color_out[3] = 255;
  for (size_t i = 1; i < text.size(); i += 2) {
    const char* end = text.data() + i + 2;
    if (std::from_chars(text.data() + i, end, color_out[i / 2], 16).ptr != end) {
      return false;
    }
  }
  return true;
}

// Whole numbers of an array that must have exactly `count` of them.
bool ParseNumbers(const toml::node_view<const toml::node>& node, size_t count, uint32_t* out) {
  const toml::array* array = node.as_array();
  if (!array || array->size() != count) {
    return false;
  }
  for (size_t i = 0; i < count; ++i) {
    const auto value = (*array)[i].value_exact<int64_t>();
    if (!value || *value < 0 || *value > xenos::kTexture2DCubeMaxWidthHeight) {
      return false;
    }
    out[i] = uint32_t(*value);
  }
  return true;
}

// ----------------------------------------------------------------------------
// Drawing: shapes as signed distances (negative inside), in texels around the
// middle of a box.
// ----------------------------------------------------------------------------

struct Box {
  float x, y, width, height;
  float side() const { return std::min(width, height); }
};

float Rounded(float x, float y, float half_width, float half_height, float radius) {
  const float dx = std::abs(x) - half_width + radius, dy = std::abs(y) - half_height + radius;
  return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) -
         radius;
}

float Line(float x, float y, float x0, float y0, float x1, float y1) {
  const float dx = x1 - x0, dy = y1 - y0;
  const float t = std::clamp(((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
  return std::hypot(x - x0 - t * dx, y - y0 - t * dy);
}

// Turns a point so that direction `index` of kDirections points up.
void Turn(size_t index, float& x, float& y) {
  const float old_x = x, old_y = y;
  switch (index) {
    case 1:
      x = old_y;
      y = -old_x;
      break;
    case 2:
      x = -old_x;
      y = -old_y;
      break;
    case 3:
      x = -old_y;
      y = old_x;
      break;
    default:
      break;
  }
}

class Painter {
 public:
  Painter(uint8_t* texels, uint32_t stride, uint32_t left, uint32_t top, uint32_t width,
          uint32_t height, const Sheet& sheet, const Font& font)
      : texels_(texels),
        stride_(stride),
        left_(int(left)),
        top_(int(top)),
        right_(int(left + width)),
        bottom_(int(top + height)),
        ink_(sheet.ink),
        font_(font) {}

  Box cell() const {
    return {float(left_), float(top_), float(right_ - left_), float(bottom_ - top_)};
  }

  // Transparent texels get the color next to the symbols' edges, which
  // filtering mixes in.
  void Clear(const std::optional<Color>& background) {
    Color color = background ? *background : ink_ ? *ink_ : kFace;
    if (!background) {
      color[3] = 0;
    }
    for (int y = top_; y < bottom_; ++y) {
      for (int x = left_; x < right_; ++x) {
        std::memcpy(Texel(x, y), color.data(), 4);
      }
    }
  }

  void DrawPlayStation(std::string_view button) {
    const Box box = cell();
    const float side = box.side();
    if (button == "a" || button == "b" || button == "x" || button == "y") {
      Body(Square(box), side / 2);
      const float r = side * 0.21f;
      const float half_line = side * 0.045f;
      if (button == "a") {
        Fill(box, Mark({126, 178, 232, 255}), [=](float x, float y) {
          return std::min(Line(x, y, -r, -r, r, r), Line(x, y, -r, r, r, -r)) - half_line;
        });
      } else if (button == "b") {
        Fill(box, Mark({232, 98, 92, 255}),
             [=](float x, float y) { return std::abs(std::hypot(x, y) - r * 1.1f) - half_line; });
      } else if (button == "x") {
        Fill(box, Mark({220, 142, 196, 255}),
             [=](float x, float y) { return std::abs(Rounded(x, y, r, r, 0.0f)) - half_line; });
      } else {
        Fill(box, Mark({82, 200, 164, 255}), [=](float x, float y) {
          const float w = r * 1.15f, top = -r * 1.2f, bottom = r * 0.8f;
          return std::min({Line(x, y, 0, top, w, bottom), Line(x, y, w, bottom, -w, bottom),
                           Line(x, y, -w, bottom, 0, top)}) -
                 half_line;
        });
      }
    } else if (button == "start" || button == "back") {
      // Options: three lines. Create / Share: three rays.
      const bool start = button == "start";
      Body(Shrunk(box, 0.0f, (box.height - side * 0.8f) / 2), side * 0.25f);
      const float r = side * 0.2f, half_line = side * 0.04f;
      Fill(box, Mark(kLine), [=](float x, float y) {
        float distance = INFINITY;
        for (float i : {-1.0f, 0.0f, 1.0f}) {
          distance = std::min(distance, start ? Line(x, y, -r, i * r * 0.8f, r, i * r * 0.8f)
                                              : Line(x, y, i * r * 0.55f, r * 0.7f, i * r * 1.3f,
                                                     -r * (i == 0.0f ? 1.0f : 0.7f)));
        }
        return distance - half_line;
      });
    } else if (button.starts_with("left_") || button.starts_with("right_")) {
      const bool left = button.starts_with("left_");
      const bool trigger = button.ends_with("trigger");
      const Box body = Shrunk(box, 0.0f, (box.height - std::min(box.height, side * 0.8f)) / 2);
      Body(body, side * (trigger ? 0.3f : 0.18f));
      Text(body, left ? trigger ? "L2" : "L1" : trigger ? "R2" : "R1");
    } else if (button.starts_with("dpad")) {
      DrawPad(DirectionsOf(button.substr(std::min(button.size(), size_t(5)))));
    } else if (button == "guide") {
      const Box round = Square(box);
      Body(round, side / 2);
      Text(round, "PS");
    } else {
      // Sticks: pressed, pushed (arrows around a smaller one), or as a whole.
      const std::string_view action = button.substr(std::min(button.size(), size_t(7)));
      const uint32_t directions = DirectionsOf(action);
      const Box square = Square(box);
      const float margin = directions ? side * 0.19f : 0.0f;
      const Box round = Shrunk(square, margin, margin);
      Body(round, round.width / 2);
      std::string label(button.starts_with("l") ? "L" : "R");
      if (action == "press") {
        Text(round, label + "3");
        return;
      }
      Text(Shrunk(round, round.width * 0.12f, round.width * 0.12f), label);
      for (size_t i = 0; i < 4; ++i) {
        if (directions & (1u << i)) {
          const float size = side * 0.3f, reach = side / 2 - side * 0.09f;
          const float x = i == 1 ? reach : i == 3 ? -reach : 0.0f;
          const float y = i == 0 ? -reach : i == 2 ? reach : 0.0f;
          Arrow(
              {square.x + side / 2 + x - size / 2, square.y + side / 2 + y - size / 2, size, size},
              i, 0.75f);
        }
      }
    }
  }

  // False, with nothing drawn, if the button has no key.
  bool DrawKeyboard(std::string_view button, const KeyOf& key_of,
                    const std::optional<Color>& background) {
    // The buttons drawn: four for a whole pad or stick, two for one axis.
    std::vector<std::string> keys;
    if (button == "dpad" || button == "lstick" || button == "rstick") {
      for (std::string_view direction : kDirections) {
        keys.push_back(key_of(std::string(button) + "_" + std::string(direction)));
      }
    } else if (button.ends_with("_x") || button.ends_with("_y")) {
      const std::string group(button.substr(0, button.size() - 1));
      const bool x = button.back() == 'x';
      keys = {key_of(group + (x ? "left" : "up")), key_of(group + (x ? "right" : "down"))};
    } else {
      keys = {key_of(button)};
    }
    if (std::any_of(keys.begin(), keys.end(), [](const std::string& key) { return key.empty(); })) {
      return false;
    }
    Clear(background);
    if (keys.size() == 1) {
      Combination(cell(), keys[0]);
      return true;
    }
    // Modifiers that all of them need are drawn once, above.
    Box box = cell();
    const std::string modifiers(ModifiersOf(keys[0]));
    if (!modifiers.empty() && std::all_of(keys.begin(), keys.end(), [&](const std::string& key) {
          return ModifiersOf(key) == modifiers;
        })) {
      const float height = box.height / (keys.size() == 4 ? 3 : 2);
      KeyRow({box.x, box.y, box.width, height}, modifiers);
      box.y += height;
      box.height -= height;
      for (std::string& key : keys) {
        key.erase(0, modifiers.size() + 1);
      }
    }
    if (keys.size() == 2) {
      const float half = box.width / 2;
      Combination({box.x, box.y, half, box.height}, keys[0]);
      Combination({box.x + half, box.y, half, box.height}, keys[1]);
      return true;
    }
    // Up above left, down and right, as on a keyboard.
    const float side = std::min(box.width / 3, box.height / 2);
    const float middle = box.x + box.width / 2, top = box.y + box.height / 2 - side;
    Combination({middle - side / 2, top, side, side}, keys[0]);
    Combination({middle + side / 2, top + side, side, side}, keys[1]);
    Combination({middle - side / 2, top + side, side, side}, keys[2]);
    Combination({middle - side * 1.5f, top + side, side, side}, keys[3]);
    return true;
  }

 private:
  static constexpr Color kFace = {30, 33, 39, 255};
  static constexpr Color kLine = {240, 242, 245, 255};

  static Box Shrunk(const Box& box, float x, float y) {
    return {box.x + x, box.y + y, box.width - 2 * x, box.height - 2 * y};
  }

  static Box Square(const Box& box) {
    return Shrunk(box, (box.width - box.side()) / 2, (box.height - box.side()) / 2);
  }

  Color Mark(const Color& color) const { return ink_ ? *ink_ : color; }

  uint8_t* Texel(int x, int y) { return texels_ + (size_t(y) * stride_ + size_t(x)) * 4; }

  void Blend(int x, int y, const Color& color, float coverage) {
    if (x < left_ || y < top_ || x >= right_ || y >= bottom_ || coverage <= 0.0f) {
      return;
    }
    uint8_t* texel = Texel(x, y);
    const float source = std::min(coverage, 1.0f) * color[3] / 255.0f;
    const float below = texel[3] / 255.0f * (1.0f - source);
    const float alpha = source + below;
    if (alpha <= 0.0f) {
      return;
    }
    for (int i = 0; i < 3; ++i) {
      texel[i] = uint8_t((color[i] * source + texel[i] * below) / alpha + 0.5f);
    }
    texel[3] = uint8_t(alpha * 255.0f + 0.5f);
  }

  template <typename Distance>
  void Fill(const Box& box, const Color& color, const Distance& distance) {
    const float middle_x = box.x + box.width / 2, middle_y = box.y + box.height / 2;
    for (int y = int(std::floor(box.y)); y < int(std::ceil(box.y + box.height)); ++y) {
      for (int x = int(std::floor(box.x)); x < int(std::ceil(box.x + box.width)); ++x) {
        Blend(x, y, color, 0.5f - distance(x + 0.5f - middle_x, y + 0.5f - middle_y));
      }
    }
  }

  // The dark plate with a light edge every symbol stands on; only its edge
  // with an ink.
  void Body(const Box& box, float radius) {
    const float half_width = box.width / 2 - 0.5f, half_height = box.height / 2 - 0.5f;
    const float line = std::max(box.side() * 0.06f, 1.0f);
    radius = std::min(radius, std::min(half_width, half_height));
    auto edge = [=](float x, float y) { return Rounded(x, y, half_width, half_height, radius); };
    if (!ink_) {
      Fill(box, kFace, edge);
    }
    Fill(box, Mark(kLine), [=](float x, float y) {
      const float distance = edge(x, y);
      return std::max(distance, -distance - line);
    });
  }

  // margin: at the sides, as a share of the box.
  void Text(const Box& box, std::string_view text, float margin = 0.2f) {
    const Box inner = Shrunk(box, box.side() * margin, box.side() * 0.2f);
    const Color color = Mark(kLine);
    font_.Draw(text, inner.x, inner.y, inner.width, inner.height,
               [&](int x, int y, float coverage) { Blend(x, y, color, coverage); });
  }

  // direction: an index in kDirections.
  void Arrow(const Box& box, size_t direction, float size) {
    const float r = box.side() * size / 2;
    Fill(box, Mark(kLine), [=](float x, float y) {
      Turn(direction, x, y);
      // Two slanted sides (at 45 degrees) and the base.
      return std::max((std::abs(x) - y - r * 0.8f) * 0.7071f, y - r * 0.45f);
    });
  }

  // The D-pad with the arms of `directions` (bits by kDirections) filled.
  void DrawPad(uint32_t directions) {
    const Box box = Square(cell());
    const float length = box.width / 2 - 0.5f, half = box.width * 0.17f;
    const float radius = box.width * 0.06f, line = std::max(box.width * 0.06f, 1.0f);
    auto edge = [=](float x, float y) {
      return std::min(Rounded(x, y, length, half, radius), Rounded(x, y, half, length, radius));
    };
    if (!ink_) {
      Fill(box, kFace, edge);
    }
    for (size_t i = 0; i < 4; ++i) {
      if (directions & (1u << i)) {
        Fill(box, Mark(kLine), [=](float x, float y) {
          Turn(i, x, y);
          return Rounded(x, y + (length + half) / 2, half, (length - half) / 2, radius);
        });
      }
    }
    Fill(box, Mark(kLine), [=](float x, float y) {
      const float distance = edge(x, y);
      return std::max(distance, -distance - line);
    });
  }

  // "Control+Shift" of "Control+Shift+Up"; empty for a single key.
  static std::string_view ModifiersOf(std::string_view key) {
    const size_t plus = key.rfind('+');
    return key.substr(0, plus == std::string_view::npos ? 0 : plus);
  }

  // The keys of "Control+Shift" side by side.
  void KeyRow(Box box, std::string_view keys) {
    box.width /= float(1 + std::count(keys.begin(), keys.end(), '+'));
    for (size_t plus; (plus = keys.find('+')) != std::string_view::npos;
         keys.remove_prefix(plus + 1)) {
      Key(box, keys.substr(0, plus));
      box.x += box.width;
    }
    Key(box, keys);
  }

  // One key or a combination: in a row if the box is wide, else the modifiers
  // above the key, where their names have the box's width.
  void Combination(const Box& box, std::string_view key) {
    const std::string_view modifiers = ModifiersOf(key);
    if (modifiers.empty() || box.width >= box.height * 1.5f) {
      KeyRow(box, key);
      return;
    }
    const float half = box.height / 2;
    KeyRow({box.x, box.y, box.width, half}, modifiers);
    Key({box.x, box.y + half, box.width, half}, key.substr(modifiers.size() + 1));
  }

  void Key(const Box& box, std::string_view key) {
    const float side = box.side();
    if (key == "LMB" || key == "RMB" || key == "MMB" || key.starts_with("Wheel")) {
      DrawMouse(box, key);
      return;
    }
    static constexpr std::pair<std::string_view, std::string_view> kLabels[] = {
        {"Backtick", "`"},      {"Minus", "-"},           {"Plus", "="},
        {"Comma", ","},         {"Period", "."},          {"Semicolon", ";"},
        {"Slash", "/"},         {"Backslash", "\\"},      {"LBracket", "["},
        {"RBracket", "]"},      {"Quote", "'"},           {"Escape", "Esc"},
        {"Return", "Enter"},    {"Backspace", "Bksp"},    {"Delete", "Del"},
        {"Insert", "Ins"},      {"PageUp", "PgUp"},       {"PageDown", "PgDn"},
        {"Control", "Ctrl"},    {"CapsLock", "Caps"},     {"NumLock", "Num"},
        {"ScrollLock", "Scr"},  {"PrintScreen", "Prt"},   {"MB4", "M4"},
        {"MB5", "M5"},          {"NumpadEnter", "Enter"}, {"NumpadPlus", "N+"},
        {"NumpadMinus", "N-"},  {"NumpadStar", "N*"},     {"NumpadSlash", "N/"},
        {"NumpadPeriod", "N."},
    };
    std::string label(key);
    for (const auto& [name, text] : kLabels) {
      if (name == key) {
        label = text;
      }
    }
    if (label.starts_with("Numpad")) {
      label.replace(0, 6, "N");
    }
    static constexpr std::string_view kArrowKeys[] = {"Up", "Right", "Down", "Left"};
    const size_t arrow = size_t(std::ranges::find(kArrowKeys, key) - std::begin(kArrowKeys));
    if (arrow < 4) {
      label.clear();
    }
    // A square key, wider for a word if there is room.
    const float width =
        std::min(box.width, side * std::max(1.0f, 0.55f + 0.3f * float(label.size())));
    const float height = std::min(box.height, side);
    const Box cap = {box.x + (box.width - width) / 2, box.y + (box.height - height) / 2, width,
                     height};
    Body(cap, height * 0.2f);
    if (arrow < 4) {
      Arrow(cap, arrow, 0.6f);
      return;
    }
    Text(cap, label, 0.12f);
  }

  void DrawMouse(const Box& box, std::string_view key) {
    const float side = box.side();
    const Box body = {box.x + box.width / 2 - side * 0.34f, box.y + box.height / 2 - side / 2,
                      side * 0.68f, side};
    const float half_width = body.width / 2 - 0.5f, half_height = side / 2 - 0.5f;
    const float line = std::max(side * 0.05f, 1.0f), split = -side * 0.06f;
    Body(body, half_width);
    auto inside = [=](float x, float y) {
      return Rounded(x, y, half_width, half_height, half_width);
    };
    // The buttons' borders, then the one meant.
    Fill(body, Mark(kLine), [=](float x, float y) {
      return std::max(inside(x, y), std::min(std::abs(y - split) - line / 2,
                                             std::max(std::abs(x) - line / 2, y - split)));
    });
    if (key == "LMB" || key == "RMB") {
      const float sign = key == "LMB" ? -1.0f : 1.0f;
      Fill(body, Mark(kLine),
           [=](float x, float y) { return std::max({inside(x, y), y - split, -x * sign}); });
      return;
    }
    const float wheel_y = (split - half_height) / 2;
    if (key == "MMB") {
      Fill(body, Mark(kLine), [=](float x, float y) {
        return Rounded(x, y - wheel_y, side * 0.1f, side * 0.17f, side * 0.1f);
      });
      return;
    }
    // The wheel: an arrow on the body below the buttons.
    Arrow({body.x, body.y + side * 0.42f, body.width, side * 0.5f}, key == "WheelUp" ? 0 : 2, 0.8f);
  }

  uint8_t* texels_;
  size_t stride_;
  int left_, top_, right_, bottom_;
  std::optional<Color> ink_;
  const Font& font_;
};

// The texture `scale` times larger, as linear filtering shows it.
std::vector<uint8_t> Enlarge(const std::vector<uint8_t>& texels, uint32_t width, uint32_t height,
                             uint32_t scale) {
  if (scale == 1) {
    return texels;
  }
  const uint32_t out_width = width * scale, out_height = height * scale;
  std::vector<uint8_t> out(size_t(out_width) * out_height * 4);
  // Texel centers in 1 / (2 * scale) steps of a guest texel.
  const int unit = int(2 * scale);
  auto position = [&](uint32_t at, uint32_t size, uint32_t& low, uint32_t& high) {
    const int offset = int(2 * at + 1) - int(scale);
    const int texel = offset < 0 ? -1 : offset / unit;
    low = uint32_t(std::max(texel, 0));
    high = std::min(uint32_t(texel + 1), size - 1);
    return offset - texel * unit;
  };
  for (uint32_t y = 0; y < out_height; ++y) {
    uint32_t y0, y1;
    const int fy = position(y, height, y0, y1);
    for (uint32_t x = 0; x < out_width; ++x) {
      uint32_t x0, x1;
      const int fx = position(x, width, x0, x1);
      for (uint32_t i = 0; i < 4; ++i) {
        auto at = [&](uint32_t column, uint32_t row) {
          return int(texels[(size_t(row) * width + column) * 4 + i]);
        };
        const int top = at(x0, y0) * (unit - fx) + at(x1, y0) * fx;
        const int bottom = at(x0, y1) * (unit - fx) + at(x1, y1) * fx;
        out[(size_t(y) * out_width + x) * 4 + i] =
            uint8_t((top * (unit - fy) + bottom * fy + unit * unit / 2) / (unit * unit));
      }
    }
  }
  return out;
}

// The next mip level. Colors are weighted with alpha, or the hidden ones of
// transparent texels would show.
std::vector<uint8_t> Halve(const std::vector<uint8_t>& texels, uint32_t width, uint32_t height) {
  const uint32_t out_width = std::max(width / 2, 1u), out_height = std::max(height / 2, 1u);
  std::vector<uint8_t> out(size_t(out_width) * out_height * 4);
  for (uint32_t y = 0; y < out_height; ++y) {
    for (uint32_t x = 0; x < out_width; ++x) {
      uint32_t color[3] = {}, weighted[3] = {}, alpha = 0;
      for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t row = std::min(y * 2 + i / 2, height - 1);
        const uint32_t column = std::min(x * 2 + i % 2, width - 1);
        const uint8_t* texel = &texels[(size_t(row) * width + column) * 4];
        for (uint32_t j = 0; j < 3; ++j) {
          color[j] += texel[j];
          weighted[j] += uint32_t(texel[j]) * texel[3];
        }
        alpha += texel[3];
      }
      uint8_t* texel = &out[(size_t(y) * out_width + x) * 4];
      for (uint32_t j = 0; j < 3; ++j) {
        texel[j] = uint8_t(alpha ? (weighted[j] + alpha / 2) / alpha : (color[j] + 2) / 4);
      }
      texel[3] = uint8_t((alpha + 2) / 4);
    }
  }
  return out;
}

bool ReadFile(const std::filesystem::path& path, uint64_t max_bytes, std::vector<uint8_t>& out) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    return false;
  }
  const std::streamoff size = file.tellg();
  if (size <= 0 || uint64_t(size) > max_bytes) {
    return false;
  }
  out.resize(size_t(size));
  file.seekg(0);
  return bool(file.read(reinterpret_cast<char*>(out.data()), size));
}

}  // namespace

std::span<const std::string_view> Buttons() {
  return kButtons;
}

bool Table::Parse(std::string_view text, std::string& error_out) {
  std::vector<Sheet> sheets;
  toml::table root;
  try {
    root = toml::parse(text);
  } catch (const toml::parse_error& error) {
    error_out = fmt::format("line {}: {}", error.source().begin.line, error.description());
    return false;
  }
  const toml::array* sheet_nodes = root["sheet"].as_array();
  if (!sheet_nodes || sheet_nodes->empty()) {
    error_out = "no [[sheet]]";
    return false;
  }
  for (const toml::node& sheet_node : *sheet_nodes) {
    const toml::table* values = sheet_node.as_table();
    const std::string where = fmt::format("sheet {}: ", sheets.size() + 1);
    auto fail = [&](std::string_view what) {
      error_out = where + std::string(what);
      return false;
    };
    if (!values) {
      return fail("not a table");
    }
    const toml::table& table = *values;
    Sheet sheet;
    const std::string key = table["key"].value_or(std::string());
    if (key.size() != 16 || !texture_replacement::ParseKey(key, sheet.key)) {
      return fail("key isn't 16 hex digits");
    }
    uint32_t size[2];
    if (!ParseNumbers(table["size"], 2, size) || !size[0] || !size[1]) {
      return fail("size isn't [width, height]");
    }
    sheet.width = size[0];
    sheet.height = size[1];
    const int64_t format = table["format"].value_or(int64_t(-1));
    if (format < 0 || format > 63 ||
        !block_codec::IsSupported(xenos::TextureFormat(uint32_t(format)))) {
      return fail("format isn't 6, 18, 19 or 20");
    }
    sheet.format = xenos::TextureFormat(uint32_t(format));
    const int64_t scale = table["scale"].value_or(int64_t(sheet.scale));
    if (scale < 1 || scale > kMaxScale) {
      return fail("scale isn't 1 to 8");
    }
    sheet.scale = uint32_t(scale);
    if (std::max(sheet.width, sheet.height) * sheet.scale > xenos::kTexture2DCubeMaxWidthHeight) {
      return fail("size times scale is over 8192");
    }
    for (const auto& [name, color] :
         {std::pair{"ink", &sheet.ink}, std::pair{"background", &sheet.background}}) {
      if (!table[name]) {
        continue;
      }
      if (!ParseColor(table[name].value_or(std::string_view()), color->emplace())) {
        return fail(fmt::format("{} isn't \"#RRGGBB\"", name));
      }
    }
    const toml::array* cells = table["cells"].as_array();
    if (!cells || cells->empty()) {
      return fail("no cells");
    }
    for (const toml::node& cell_node : *cells) {
      const toml::table* cell_values = cell_node.as_table();
      if (!cell_values) {
        return fail("a cell isn't a table");
      }
      Cell cell;
      cell.button = (*cell_values)["button"].value_or(std::string());
      if (std::find(std::begin(kButtons), std::end(kButtons), cell.button) == std::end(kButtons)) {
        return fail(fmt::format("unknown button \"{}\"", cell.button));
      }
      uint32_t rect[4];
      if (!ParseNumbers((*cell_values)["rect"], 4, rect) || !rect[2] || !rect[3] ||
          rect[0] + rect[2] > sheet.width || rect[1] + rect[3] > sheet.height) {
        return fail(fmt::format("the rect of \"{}\" isn't [x, y, width, height] inside the size",
                                cell.button));
      }
      cell.x = rect[0];
      cell.y = rect[1];
      cell.width = rect[2];
      cell.height = rect[3];
      sheet.cells.push_back(std::move(cell));
    }
    sheets.push_back(std::move(sheet));
  }
  sheets_ = std::move(sheets);
  return true;
}

bool Table::MayHave(xenos::TextureFormat format, uint32_t width, uint32_t height) const {
  return std::any_of(sheets_.begin(), sheets_.end(), [&](const Sheet& sheet) {
    return sheet.format == format && sheet.width == width && sheet.height == height;
  });
}

const Sheet* Table::Find(uint64_t key, xenos::TextureFormat format, uint32_t width,
                         uint32_t height) const {
  for (const Sheet& sheet : sheets_) {
    if (sheet.key == key && sheet.format == format && sheet.width == width &&
        sheet.height == height) {
      return &sheet;
    }
  }
  return nullptr;
}

struct Font::Data {
  std::vector<uint8_t> file;
  stbtt_fontinfo info;
};

Font::Font() = default;
Font::~Font() = default;

bool Font::Load(std::vector<uint8_t> file) {
  auto data = std::make_unique<Data>();
  data->file = std::move(file);
  const int offset =
      data->file.size() < 12 ? -1 : stbtt_GetFontOffsetForIndex(data->file.data(), 0);
  if (offset < 0 || !stbtt_InitFont(&data->info, data->file.data(), offset)) {
    return false;
  }
  data_ = std::move(data);
  return true;
}

void Font::Draw(std::string_view text, float x, float y, float width, float height,
                const std::function<void(int, int, float)>& blend) const {
  if (!data_ || text.empty()) {
    return;
  }
  const stbtt_fontinfo& info = data_->info;
  // The box the text's outlines take, in font units, y up.
  int pen = 0, left = INT32_MAX, right = INT32_MIN, bottom = INT32_MAX, top = INT32_MIN;
  std::vector<int> pens;
  for (size_t i = 0; i < text.size(); ++i) {
    pens.push_back(pen);
    int x0, y0, x1, y1;
    if (stbtt_GetCodepointBox(&info, uint8_t(text[i]), &x0, &y0, &x1, &y1)) {
      left = std::min(left, pen + x0);
      right = std::max(right, pen + x1);
      bottom = std::min(bottom, y0);
      top = std::max(top, y1);
    }
    int advance, bearing;
    stbtt_GetCodepointHMetrics(&info, uint8_t(text[i]), &advance, &bearing);
    pen += advance;
    if (i + 1 < text.size()) {
      pen += stbtt_GetCodepointKernAdvance(&info, uint8_t(text[i]), uint8_t(text[i + 1]));
    }
  }
  if (left >= right || bottom >= top) {
    return;
  }
  // Capitals fill the box's height; the rest keeps its size and place next to
  // them, or a comma would look like a quote.
  int cap_x0, cap_bottom, cap_x1, cap_top;
  if (!stbtt_GetCodepointBox(&info, 'H', &cap_x0, &cap_bottom, &cap_x1, &cap_top)) {
    cap_bottom = bottom;
    cap_top = top;
  }
  const float scale =
      std::min({width / float(right - left), height / float(std::max(cap_top - cap_bottom, 1)),
                height / float(top - bottom)});
  const float origin_x = x + width / 2 - float(left + right) / 2 * scale;
  const float baseline = y + height / 2 + float(cap_bottom + cap_top) / 2 * scale;
  for (size_t i = 0; i < text.size(); ++i) {
    const float glyph_x = origin_x + float(pens[i]) * scale;
    const float shift_x = glyph_x - std::floor(glyph_x);
    const float shift_y = baseline - std::floor(baseline);
    int bitmap_width, bitmap_height, offset_x, offset_y;
    unsigned char* bitmap =
        stbtt_GetCodepointBitmapSubpixel(&info, scale, scale, shift_x, shift_y, uint8_t(text[i]),
                                         &bitmap_width, &bitmap_height, &offset_x, &offset_y);
    if (!bitmap) {
      continue;
    }
    for (int row = 0; row < bitmap_height; ++row) {
      for (int column = 0; column < bitmap_width; ++column) {
        blend(int(std::floor(glyph_x)) + offset_x + column,
              int(std::floor(baseline)) + offset_y + row,
              bitmap[row * bitmap_width + column] / 255.0f);
      }
    }
    stbtt_FreeBitmap(bitmap, nullptr);
  }
}

bool MakeImage(const Sheet& sheet, const uint8_t* guest, size_t guest_size,
               uint32_t guest_level_count, input::ButtonIconSet set, const KeyOf& key_of,
               const Font& font, texture_replacement::Image& image_out, bool decompressed) {
  std::vector<uint8_t> texels;
  if (!block_codec::Decode(sheet.format, sheet.width, sheet.height, guest, guest_size, texels)) {
    return false;
  }
  texels = Enlarge(texels, sheet.width, sheet.height, sheet.scale);
  uint32_t width = sheet.width * sheet.scale, height = sheet.height * sheet.scale;
  for (const Cell& cell : sheet.cells) {
    Painter painter(texels.data(), width, cell.x * sheet.scale, cell.y * sheet.scale,
                    cell.width * sheet.scale, cell.height * sheet.scale, sheet, font);
    if (set == input::ButtonIconSet::kKeyboard) {
      painter.DrawKeyboard(cell.button, key_of, sheet.background);
    } else if (set == input::ButtonIconSet::kPlayStation) {
      painter.Clear(sheet.background);
      painter.DrawPlayStation(cell.button);
    }
  }

  texture_replacement::Image image;
  image.format = decompressed ? xenos::TextureFormat::k_8_8_8_8 : sheet.format;
  image.block_size = texture_replacement::GetBlockSize(image.format);
  image.width = width;
  image.height = height;
  const uint32_t level_count = texture_replacement::GetReplacementLevelCount(
      sheet.width, sheet.height, guest_level_count, width, height);
  for (uint32_t i = 0; i < level_count; ++i) {
    if (i) {
      texels = Halve(texels, width, height);
      width = std::max(width / 2, 1u);
      height = std::max(height / 2, 1u);
    }
    texture_replacement::Image::Level level;
    level.width = width;
    level.height = height;
    level.row_count = (height + image.block_size - 1) / image.block_size;
    const size_t size = block_codec::GetLevelSize(image.format, width, height);
    level.row_bytes = uint32_t(size / level.row_count);
    level.offset = image.data.size();
    image.data.resize(level.offset + size);
    if (decompressed) {
      std::copy(texels.begin(), texels.end(), image.data.begin() + ptrdiff_t(level.offset));
    } else {
      block_codec::Encode(sheet.format, width, height, texels.data(),
                          image.data.data() + level.offset);
    }
    image.levels.push_back(level);
  }
  image_out = std::move(image);
  return true;
}

const Source* GetSource() {
  static const std::unique_ptr<Source> source = []() -> std::unique_ptr<Source> {
    const std::filesystem::path path = rex::input::GetButtonIconTablePath();
    std::vector<uint8_t> file;
    if (!ReadFile(path, kMaxTableBytes, file)) {
      // Not a fault: a title without a table keeps its own icons.
      REXGPU_INFO("Button icons: no table at {}", rex::path_to_utf8(path));
      return nullptr;
    }
    auto loaded = std::make_unique<Source>();
    std::string error;
    if (!loaded->table.Parse({reinterpret_cast<const char*>(file.data()), file.size()}, error)) {
      REXGPU_WARN("Button icons: can't use {}: {}", rex::path_to_utf8(path), error);
      return nullptr;
    }
    // The overlay's own choice of fonts: the launcher's, then the system's.
    const std::vector<std::filesystem::path> fonts = rex::ui::GetOverlayFontPaths();
    if (std::none_of(fonts.begin(), fonts.end(), [&](const std::filesystem::path& font) {
          return ReadFile(font, uint64_t(64) << 20, file) && loaded->font.Load(file);
        })) {
      REXGPU_WARN("Button icons: off, no font found for their letters");
      return nullptr;
    }
    rex::input::StartButtonIcons();
    REXGPU_INFO("Button icons: {} texture(s) in {}", loaded->table.sheets().size(),
                rex::path_to_utf8(path));
    return loaded;
  }();
  return source.get();
}

}  // namespace rex::graphics::button_icons
