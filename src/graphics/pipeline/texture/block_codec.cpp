/**
 * @file        graphics/pipeline/texture/block_codec.cpp
 * @brief       BC1, BC2 and BC3 decoding and encoding. See
 *              rex/graphics/pipeline/texture/block_codec.h.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/pipeline/texture/block_codec.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include <rex/graphics/pipeline/texture/replacement.h>

namespace rex::graphics::block_codec {

namespace {

constexpr uint32_t kTexels = 16;

using Color = std::array<int, 3>;
// R, G, B, A of a block's texels, row by row.
using Block = std::array<std::array<uint8_t, 4>, kTexels>;

Color Unpack565(uint32_t packed) {
  const int r = int(packed >> 11) & 31, g = int(packed >> 5) & 63, b = int(packed) & 31;
  return {(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)};
}

uint32_t Pack565(const std::array<float, 3>& color) {
  auto quantize = [](float value, float levels) {
    return uint32_t(std::clamp(value / 255.0f * levels + 0.5f, 0.0f, levels));
  };
  return (quantize(color[0], 31.0f) << 11) | (quantize(color[1], 63.0f) << 5) |
         quantize(color[2], 31.0f);
}

// four_colors: always in BC2 and BC3, if color0 > color1 in BC1. Otherwise the
// third color is the middle one and the fourth transparent black.
std::array<Color, 4> MakeColorPalette(uint32_t color0, uint32_t color1, bool four_colors) {
  const Color a = Unpack565(color0), b = Unpack565(color1);
  std::array<Color, 4> palette = {a, b, Color{}, Color{}};
  for (size_t i = 0; i < 3; ++i) {
    palette[2][i] = four_colors ? (2 * a[i] + b[i]) / 3 : (a[i] + b[i]) / 2;
    palette[3][i] = four_colors ? (a[i] + 2 * b[i]) / 3 : 0;
  }
  return palette;
}

std::array<int, 8> MakeAlphaPalette(int alpha0, int alpha1) {
  std::array<int, 8> palette = {alpha0, alpha1, 0, 0, 0, 0, 0, 255};
  const int steps = alpha0 > alpha1 ? 7 : 5;
  for (int i = 1; i < steps; ++i) {
    palette[size_t(i) + 1] = ((steps - i) * alpha0 + i * alpha1) / steps;
  }
  return palette;
}

void DecodeColor(const uint8_t* data, bool bc1, Block& block) {
  const uint32_t color0 = data[0] | (uint32_t(data[1]) << 8);
  const uint32_t color1 = data[2] | (uint32_t(data[3]) << 8);
  const bool four_colors = !bc1 || color0 > color1;
  const std::array<Color, 4> palette = MakeColorPalette(color0, color1, four_colors);
  for (uint32_t i = 0; i < kTexels; ++i) {
    const uint32_t index = (data[4 + i / 4] >> (i % 4 * 2)) & 3;
    for (size_t j = 0; j < 3; ++j) {
      block[i][j] = uint8_t(palette[index][j]);
    }
    if (bc1) {
      block[i][3] = !four_colors && index == 3 ? 0 : 255;
    }
  }
}

void DecodeAlpha(const uint8_t* data, Block& block) {
  const std::array<int, 8> palette = MakeAlphaPalette(data[0], data[1]);
  uint64_t indices = 0;
  for (uint32_t i = 0; i < 6; ++i) {
    indices |= uint64_t(data[2 + i]) << (8 * i);
  }
  for (uint32_t i = 0; i < kTexels; ++i) {
    block[i][3] = uint8_t(palette[(indices >> (3 * i)) & 7]);
  }
}

// Colors for the texels whose alpha is at least min_alpha; the others get the
// transparent color (min_alpha is 0 where the format has none).
struct ColorFit {
  uint32_t color0 = 0, color1 = 0;
  uint32_t indices = 0;
  int64_t error = INT64_MAX;
};

ColorFit FitColors(const Block& block, int min_alpha, bool three_colors,
                   const std::array<float, 3>& end_a, const std::array<float, 3>& end_b) {
  ColorFit fit;
  fit.color0 = Pack565(end_a);
  fit.color1 = Pack565(end_b);
  if ((fit.color0 > fit.color1) == three_colors) {
    std::swap(fit.color0, fit.color1);
  }
  // Equal ends can't make BC1's four color mode: index 0 only, which is the
  // same color in both.
  const bool equal = fit.color0 == fit.color1;
  const auto palette = MakeColorPalette(fit.color0, fit.color1, !three_colors);
  fit.error = 0;
  for (uint32_t i = 0; i < kTexels; ++i) {
    if (block[i][3] < min_alpha) {
      fit.indices |= uint32_t(3) << (2 * i);
      continue;
    }
    uint32_t best = 0;
    int best_error = INT32_MAX;
    for (uint32_t index = 0; index < (equal ? 1u : three_colors ? 3u : 4u); ++index) {
      int error = 0;
      for (size_t j = 0; j < 3; ++j) {
        const int difference = int(block[i][j]) - palette[index][j];
        error += difference * difference;
      }
      if (error < best_error) {
        best_error = error;
        best = index;
      }
    }
    fit.indices |= best << (2 * i);
    fit.error += best_error;
  }
  return fit;
}

// bc1: the block chooses its mode by the order of its colors, and texels below
// half alpha are transparent.
void EncodeColor(const Block& block, bool bc1, uint8_t* data_out) {
  const int min_alpha = bc1 ? 128 : 0;
  std::array<float, 3> mean = {};
  float count = 0.0f;
  for (const auto& texel : block) {
    if (texel[3] < min_alpha) {
      continue;
    }
    for (size_t j = 0; j < 3; ++j) {
      mean[j] += texel[j];
    }
    count += 1.0f;
  }
  ColorFit fit;
  if (count == 0.0f) {
    fit.indices = UINT32_MAX;
  } else if (std::all_of(block.begin(), block.end(),
                         [&](const auto& texel) {
                           return !std::memcmp(texel.data(), block[0].data(), 3);
                         }) &&
             count == float(kTexels)) {
    // One color, as most of a sheet is.
    fit.color0 = fit.color1 = Pack565({float(block[0][0]), float(block[0][1]), float(block[0][2])});
  } else {
    const bool three_colors = count < float(kTexels);
    for (float& value : mean) {
      value /= count;
    }
    // The ends of the colors along their main axis (power iteration on the
    // covariance).
    float covariance[3][3] = {};
    for (const auto& texel : block) {
      if (texel[3] < min_alpha) {
        continue;
      }
      for (size_t j = 0; j < 3; ++j) {
        for (size_t k = 0; k < 3; ++k) {
          covariance[j][k] += (texel[j] - mean[j]) * (texel[k] - mean[k]);
        }
      }
    }
    // From the axis of the channel that varies most, so it can't start at a
    // right angle to the main one.
    size_t widest = 0;
    for (size_t j = 1; j < 3; ++j) {
      if (covariance[j][j] > covariance[widest][widest]) {
        widest = j;
      }
    }
    std::array<float, 3> axis = {covariance[widest][0], covariance[widest][1],
                                 covariance[widest][2]};
    for (int iteration = 0; iteration < 6; ++iteration) {
      std::array<float, 3> next = {};
      float largest = 0.0f;
      for (size_t j = 0; j < 3; ++j) {
        for (size_t k = 0; k < 3; ++k) {
          next[j] += covariance[j][k] * axis[k];
        }
        largest = std::max(largest, std::abs(next[j]));
      }
      if (largest < 1e-6f) {
        break;
      }
      for (size_t j = 0; j < 3; ++j) {
        axis[j] = next[j] / largest;
      }
    }
    const float length_squared = axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2];
    float low = 0.0f, high = 0.0f;
    if (length_squared > 0.0f) {
      for (const auto& texel : block) {
        if (texel[3] < min_alpha) {
          continue;
        }
        float position = 0.0f;
        for (size_t j = 0; j < 3; ++j) {
          position += (texel[j] - mean[j]) * axis[j];
        }
        low = std::min(low, position / length_squared);
        high = std::max(high, position / length_squared);
      }
    }
    std::array<float, 3> end_a, end_b;
    for (size_t j = 0; j < 3; ++j) {
      end_a[j] = mean[j] + axis[j] * high;
      end_b[j] = mean[j] + axis[j] * low;
    }
    fit = FitColors(block, min_alpha, three_colors, end_a, end_b);
    // Then the ends that suit the chosen indices best (least squares), kept
    // while they help.
    for (int iteration = 0; iteration < 2 && fit.error; ++iteration) {
      static constexpr float kFourWeights[4] = {1.0f, 0.0f, 2.0f / 3.0f, 1.0f / 3.0f};
      static constexpr float kThreeWeights[4] = {1.0f, 0.0f, 0.5f, 0.0f};
      const float* weights = three_colors ? kThreeWeights : kFourWeights;
      float aa = 0.0f, ab = 0.0f, bb = 0.0f;
      std::array<float, 3> ax = {}, bx = {};
      for (uint32_t i = 0; i < kTexels; ++i) {
        if (block[i][3] < min_alpha) {
          continue;
        }
        const float a = weights[(fit.indices >> (2 * i)) & 3], b = 1.0f - a;
        aa += a * a;
        ab += a * b;
        bb += b * b;
        for (size_t j = 0; j < 3; ++j) {
          ax[j] += a * block[i][j];
          bx[j] += b * block[i][j];
        }
      }
      const float determinant = aa * bb - ab * ab;
      if (std::abs(determinant) < 1e-4f) {
        break;
      }
      for (size_t j = 0; j < 3; ++j) {
        end_a[j] = std::clamp((ax[j] * bb - bx[j] * ab) / determinant, 0.0f, 255.0f);
        end_b[j] = std::clamp((bx[j] * aa - ax[j] * ab) / determinant, 0.0f, 255.0f);
      }
      const ColorFit refined = FitColors(block, min_alpha, three_colors, end_a, end_b);
      if (refined.error >= fit.error) {
        break;
      }
      fit = refined;
    }
  }
  data_out[0] = uint8_t(fit.color0);
  data_out[1] = uint8_t(fit.color0 >> 8);
  data_out[2] = uint8_t(fit.color1);
  data_out[3] = uint8_t(fit.color1 >> 8);
  for (uint32_t i = 0; i < 4; ++i) {
    data_out[4 + i] = uint8_t(fit.indices >> (8 * i));
  }
}

void EncodeAlpha(const Block& block, uint8_t* data_out) {
  // Between the block's ends, or, with exact 0 and 255 (the edge of a shape),
  // between the ends of the rest.
  int low = 255, high = 0, inner_low = 255, inner_high = 0;
  for (const auto& texel : block) {
    const int alpha = texel[3];
    low = std::min(low, alpha);
    high = std::max(high, alpha);
    if (alpha != 0 && alpha != 255) {
      inner_low = std::min(inner_low, alpha);
      inner_high = std::max(inner_high, alpha);
    }
  }
  int best_error = INT32_MAX;
  auto fit = [&](int alpha0, int alpha1) {
    const std::array<int, 8> palette = MakeAlphaPalette(alpha0, alpha1);
    uint64_t indices = 0;
    int total = 0;
    for (uint32_t i = 0; i < kTexels; ++i) {
      uint32_t best = 0;
      int best_texel = INT32_MAX;
      for (uint32_t index = 0; index < 8; ++index) {
        const int difference = int(block[i][3]) - palette[index];
        if (difference * difference < best_texel) {
          best_texel = difference * difference;
          best = index;
        }
      }
      indices |= uint64_t(best) << (3 * i);
      total += best_texel;
    }
    if (total < best_error) {
      best_error = total;
      data_out[0] = uint8_t(alpha0);
      data_out[1] = uint8_t(alpha1);
      for (uint32_t i = 0; i < 6; ++i) {
        data_out[2 + i] = uint8_t(indices >> (8 * i));
      }
    }
  };
  fit(high, low);
  if (best_error) {
    fit(std::min(inner_low, inner_high), inner_high);
  }
}

}  // namespace

bool IsSupported(xenos::TextureFormat format) {
  return format == xenos::TextureFormat::k_DXT1 || format == xenos::TextureFormat::k_DXT2_3 ||
         format == xenos::TextureFormat::k_DXT4_5 || format == xenos::TextureFormat::k_8_8_8_8;
}

size_t GetLevelSize(xenos::TextureFormat format, uint32_t width, uint32_t height) {
  const uint32_t block_size = texture_replacement::GetBlockSize(format);
  return size_t((width + block_size - 1) / block_size) * ((height + block_size - 1) / block_size) *
         texture_replacement::GetBytesPerBlock(format);
}

bool Decode(xenos::TextureFormat format, uint32_t width, uint32_t height, const uint8_t* data,
            size_t data_size, std::vector<uint8_t>& texels_out) {
  if (!IsSupported(format) || data_size < GetLevelSize(format, width, height)) {
    return false;
  }
  texels_out.resize(size_t(width) * height * 4);
  if (format == xenos::TextureFormat::k_8_8_8_8) {
    for (size_t i = 0; i < texels_out.size(); i += 4) {
      texels_out[i] = data[i + 2];
      texels_out[i + 1] = data[i + 1];
      texels_out[i + 2] = data[i];
      texels_out[i + 3] = data[i + 3];
    }
    return true;
  }
  const bool bc1 = format == xenos::TextureFormat::k_DXT1;
  for (uint32_t y = 0; y < height; y += 4) {
    for (uint32_t x = 0; x < width; x += 4) {
      Block block = {};
      if (format == xenos::TextureFormat::k_DXT2_3) {
        for (uint32_t i = 0; i < kTexels; ++i) {
          block[i][3] = uint8_t(((data[i / 2] >> (i % 2 * 4)) & 15) * 17);
        }
      } else if (!bc1) {
        DecodeAlpha(data, block);
      }
      data += bc1 ? 0 : 8;
      DecodeColor(data, bc1, block);
      data += 8;
      const uint32_t columns = std::min(width - x, 4u);
      for (uint32_t row = 0; row < std::min(height - y, 4u); ++row) {
        std::memcpy(&texels_out[(size_t(y + row) * width + x) * 4], &block[row * 4], columns * 4);
      }
    }
  }
  return true;
}

void Encode(xenos::TextureFormat format, uint32_t width, uint32_t height, const uint8_t* texels,
            uint8_t* data_out) {
  if (format == xenos::TextureFormat::k_8_8_8_8) {
    for (size_t i = 0; i < size_t(width) * height * 4; i += 4) {
      data_out[i] = texels[i + 2];
      data_out[i + 1] = texels[i + 1];
      data_out[i + 2] = texels[i];
      data_out[i + 3] = texels[i + 3];
    }
    return;
  }
  const bool bc1 = format == xenos::TextureFormat::k_DXT1;
  for (uint32_t y = 0; y < height; y += 4) {
    for (uint32_t x = 0; x < width; x += 4) {
      Block block;
      for (uint32_t i = 0; i < kTexels; ++i) {
        // A level smaller than a block repeats its last texels.
        const uint32_t texel_x = std::min(x + i % 4, width - 1);
        const uint32_t texel_y = std::min(y + i / 4, height - 1);
        std::memcpy(block[i].data(), &texels[(size_t(texel_y) * width + texel_x) * 4], 4);
      }
      if (format == xenos::TextureFormat::k_DXT2_3) {
        for (uint32_t i = 0; i < kTexels; i += 2) {
          data_out[i / 2] = uint8_t(((block[i][3] + 8) / 17) | (((block[i + 1][3] + 8) / 17) << 4));
        }
      } else if (!bc1) {
        EncodeAlpha(block, data_out);
      }
      data_out += bc1 ? 0 : 8;
      EncodeColor(block, bc1, data_out);
      data_out += 8;
    }
  }
}

}  // namespace rex::graphics::block_codec
