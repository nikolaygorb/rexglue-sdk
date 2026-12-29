/**
 * @file        rex/graphics/pipeline/texture/block_codec.h
 * @brief       Texture levels to RGBA8 texels and back on the CPU, for images
 *              made at run time (button_icons.h)
 *
 * Levels are laid out as in texture_replacement::Image: rows of blocks without
 * padding (k_8_8_8_8: B, G, R, A texels). Texels are R, G, B, A.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <rex/graphics/xenos.h>

namespace rex::graphics::block_codec {

// k_DXT1, k_DXT2_3, k_DXT4_5 and k_8_8_8_8.
bool IsSupported(xenos::TextureFormat format);

size_t GetLevelSize(xenos::TextureFormat format, uint32_t width, uint32_t height);

// False if the format isn't supported or the data is too short.
bool Decode(xenos::TextureFormat format, uint32_t width, uint32_t height, const uint8_t* data,
            size_t data_size, std::vector<uint8_t>& texels_out);

// Writes GetLevelSize bytes. k_DXT1 texels are transparent below half alpha.
void Encode(xenos::TextureFormat format, uint32_t width, uint32_t height, const uint8_t* texels,
            uint8_t* data_out);

}  // namespace rex::graphics::block_codec
