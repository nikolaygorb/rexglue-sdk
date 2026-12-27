/**
 * @file        graphics/pipeline/shader/game_data_unpack.h
 * @brief       Unpacking of the game files shaders are restored from
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace rex::graphics {

enum class GameDataPacking {
  kRaw,
  // A zlib stream.
  kZlib,
  // An LZ4 block, without a frame.
  kLz4,
  // XMemCompress: LZX in frames of up to 32 KB unpacked, each after its sizes.
  kLzx,
  // Okumura's LZSS: 4 KB of spaces before the data, matches of 3 to 18 bytes.
  kLzss,
  // An LZO1X block with its end marker (Unreal Engine 3 packages).
  kLzo,
};

// By its name in a recipe file: raw, zlib, lz4, lzx, lzss, lzo.
std::optional<GameDataPacking> ParseGameDataPacking(std::string_view name);

// Fills `unpacked`; false when the data doesn't give that many bytes.
// window_bits: of LZX only.
bool UnpackGameData(GameDataPacking packing, uint32_t window_bits,
                    std::span<const uint8_t> packed, std::span<uint8_t> unpacked);

}  // namespace rex::graphics
