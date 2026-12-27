/**
 * @file        graphics/pipeline/shader/game_data_unpack.cpp
 * @brief       Unpacking of the game files shaders are restored from
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/pipeline/shader/game_data_unpack.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <vector>

// Implemented in ui/image_decode.cpp.
#include <stb/stb_image.h>

#include <rex/system/lzx.h>

namespace rex::graphics {
namespace {

using Input = std::span<const uint8_t>;
using Output = std::span<uint8_t>;

bool Inflate(Input packed, Output unpacked) {
  if (packed.size() > INT_MAX || unpacked.size() > INT_MAX) {
    return false;
  }
  return stbi_zlib_decode_buffer(reinterpret_cast<char*>(unpacked.data()), int(unpacked.size()),
                                 reinterpret_cast<const char*>(packed.data()),
                                 int(packed.size())) == int(unpacked.size());
}

bool UnpackLz4(Input packed, Output unpacked) {
  size_t in = 0, out = 0;
  auto extend = [&](size_t& length) {
    uint8_t more;
    do {
      if (in >= packed.size()) {
        return false;
      }
      more = packed[in++];
      length += more;
    } while (more == 0xFF);
    return true;
  };
  while (in < packed.size()) {
    const uint8_t token = packed[in++];
    size_t literals = token >> 4;
    if (literals == 15 && !extend(literals)) {
      return false;
    }
    if (literals > packed.size() - in || literals > unpacked.size() - out) {
      return false;
    }
    std::copy_n(packed.begin() + in, literals, unpacked.begin() + out);
    in += literals;
    out += literals;
    if (in == packed.size()) {
      break;  // The last sequence has no match.
    }
    if (packed.size() - in < 2) {
      return false;
    }
    const size_t distance = packed[in] | size_t(packed[in + 1]) << 8;
    in += 2;
    size_t match = token & 15;
    if (match == 15 && !extend(match)) {
      return false;
    }
    match += 4;
    if (!distance || distance > out || match > unpacked.size() - out) {
      return false;
    }
    // Byte by byte: the match may overlap what it makes.
    for (; match; --match, ++out) {
      unpacked[out] = unpacked[out - distance];
    }
  }
  return out == unpacked.size();
}

bool UnpackLzx(uint32_t window_bits, Input packed, Output unpacked) {
  if (window_bits < 15 || window_bits > 21) {
    return false;
  }
  constexpr size_t kFrameSize = 0x8000;
  std::vector<uint8_t> stream;
  stream.reserve(packed.size());
  size_t in = 0, out = 0;
  auto read_u16 = [&](size_t at) { return size_t(packed[at]) << 8 | packed[at + 1]; };
  while (out < unpacked.size()) {
    size_t frame = kFrameSize, size;
    if (in < packed.size() && packed[in] == 0xFF) {
      if (packed.size() - in < 5) {
        return false;
      }
      frame = read_u16(in + 1);
      size = read_u16(in + 3);
      in += 5;
    } else {
      if (packed.size() - in < 2) {
        return false;
      }
      size = read_u16(in);
      in += 2;
    }
    if (!frame || !size || size > packed.size() - in) {
      return false;
    }
    stream.insert(stream.end(), packed.begin() + in, packed.begin() + in + size);
    in += size;
    out += frame;
  }
  return lzx_decompress(stream.data(), stream.size(), unpacked.data(), unpacked.size(),
                        1u << window_bits, nullptr, 0) == 0;
}

bool UnpackLzss(Input packed, Output unpacked) {
  constexpr size_t kWindow = 4096, kStart = 0xFEE;
  size_t in = 0, out = 0;
  while (out < unpacked.size()) {
    if (in >= packed.size()) {
      return false;
    }
    const uint8_t flags = packed[in++];
    for (uint32_t bit = 0; bit < 8 && out < unpacked.size(); ++bit) {
      if (flags >> bit & 1) {
        if (in >= packed.size()) {
          return false;
        }
        unpacked[out++] = packed[in++];
        continue;
      }
      if (packed.size() - in < 2) {
        return false;
      }
      // The place in the window, not the distance.
      const size_t place = packed[in] | size_t(packed[in + 1] & 0xF0) << 4;
      size_t match = (packed[in + 1] & 0x0F) + 3;
      in += 2;
      size_t distance = (kStart + out - place) % kWindow;
      if (!distance) {
        distance = kWindow;
      }
      for (; match && out < unpacked.size(); --match, ++out) {
        unpacked[out] = distance > out ? uint8_t(' ') : unpacked[out - distance];
      }
    }
  }
  return true;
}

bool UnpackLzo(Input packed, Output unpacked) {
  // What a short instruction means depends on the literals before it.
  constexpr size_t kAfterLiteralRun = 4;
  size_t in = 0, out = 0, literals_before = 0;
  auto extend = [&](size_t& length) {
    for (; in < packed.size() && !packed[in]; ++in) {
      length += 255;
    }
    if (in >= packed.size()) {
      return false;
    }
    length += packed[in++];
    return true;
  };
  auto copy_literals = [&](size_t count) {
    if (count > packed.size() - in || count > unpacked.size() - out) {
      return false;
    }
    std::copy_n(packed.begin() + in, count, unpacked.begin() + out);
    in += count;
    out += count;
    return true;
  };
  if (packed[0] > 17) {
    const size_t count = packed[in++] - 17;
    if (!copy_literals(count)) {
      return false;
    }
    literals_before = std::min(count, kAfterLiteralRun);
  }
  while (in < packed.size()) {
    const size_t code = packed[in++];
    if (code < 16 && !literals_before) {
      size_t count = code;
      if (!count) {
        count = 15;
        if (!extend(count)) {
          return false;
        }
      }
      if (!copy_literals(count + 3)) {
        return false;
      }
      literals_before = kAfterLiteralRun;
      continue;
    }
    size_t match, distance, literals;
    if (code >= 64 || code < 16) {
      if (in >= packed.size()) {
        return false;
      }
      const size_t high = packed[in++];
      literals = code & 3;
      if (code >= 64) {
        match = (code >> 5) + 1;
        distance = (high << 3) + (code >> 2 & 7) + 1;
      } else {
        const bool after_run = literals_before == kAfterLiteralRun;
        match = after_run ? 3 : 2;
        distance = (high << 2) + (code >> 2) + (after_run ? 2049 : 1);
      }
    } else {
      const size_t length_mask = code >= 32 ? 31 : 7;
      match = code & length_mask;
      if (!match) {
        match = length_mask;
        if (!extend(match)) {
          return false;
        }
      }
      match += 2;
      if (packed.size() - in < 2) {
        return false;
      }
      const size_t word = packed[in] | size_t(packed[in + 1]) << 8;
      in += 2;
      literals = word & 3;
      distance = word >> 2;
      if (code >= 32) {
        ++distance;
      } else {
        distance += (code & 8) << 11;
        if (!distance) {
          return in == packed.size() && out == unpacked.size();
        }
        distance += 0x4000;
      }
    }
    if (distance > out || match > unpacked.size() - out) {
      return false;
    }
    // Byte by byte: the match may overlap what it makes.
    for (; match; --match, ++out) {
      unpacked[out] = unpacked[out - distance];
    }
    if (!copy_literals(literals)) {
      return false;
    }
    literals_before = literals;
  }
  return false;  // No end marker.
}

}  // namespace

std::optional<GameDataPacking> ParseGameDataPacking(std::string_view name) {
  constexpr std::pair<std::string_view, GameDataPacking> kNames[] = {
      {"raw", GameDataPacking::kRaw},   {"zlib", GameDataPacking::kZlib},
      {"lz4", GameDataPacking::kLz4},   {"lzx", GameDataPacking::kLzx},
      {"lzss", GameDataPacking::kLzss}, {"lzo", GameDataPacking::kLzo},
  };
  for (const auto& [known, packing] : kNames) {
    if (name == known) {
      return packing;
    }
  }
  return std::nullopt;
}

bool UnpackGameData(GameDataPacking packing, uint32_t window_bits,
                    std::span<const uint8_t> packed, std::span<uint8_t> unpacked) {
  if (packed.empty() || unpacked.empty()) {
    return false;
  }
  switch (packing) {
    case GameDataPacking::kRaw:
      if (packed.size() != unpacked.size()) {
        return false;
      }
      std::memcpy(unpacked.data(), packed.data(), packed.size());
      return true;
    case GameDataPacking::kZlib:
      return Inflate(packed, unpacked);
    case GameDataPacking::kLz4:
      return UnpackLz4(packed, unpacked);
    case GameDataPacking::kLzx:
      return UnpackLzx(window_bits, packed, unpacked);
    case GameDataPacking::kLzss:
      return UnpackLzss(packed, unpacked);
    case GameDataPacking::kLzo:
      return UnpackLzo(packed, unpacked);
  }
  return false;
}

}  // namespace rex::graphics
