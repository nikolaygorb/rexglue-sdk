/**
 * @file        graphics/pipeline/texture/point_fetch.h
 * @brief       Fetch constant filters a point sampling instruction depends on
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

#include <rex/graphics/xenos.h>

namespace rex::graphics::texture_util {

// Bits of texture_integer_scale_bits (see TextureCache::GetIntegerScaleBits) for
// a fetch instruction with its own point magnification and minification filters.
// It returns one texel only if the filters it leaves to the fetch constant don't
// blend either. Taken here rather than from the fetch constant in the shader: a
// shader specialized for its fetch parameters has the exponent of word 3 only,
// and one for zero exponents doesn't have the word at all.

// No anisotropic filtering.
constexpr uint32_t kScaleBitsNoAnisotropy = UINT32_C(1) << 27;
// No linear filtering between mip levels, or a single level.
constexpr uint32_t kScaleBitsNoMipBlend = UINT32_C(1) << 28;

// The bits for the fetch constant, scale_bits being the rest of them. None if no
// component is scaled to an integer: the shader doesn't read them then, and the
// common values of scale_bits have to stay exact for the shader specialization.
inline uint32_t GetUnblendedScaleBits(const xenos::xe_gpu_texture_fetch_t& fetch,
                                      uint32_t scale_bits) {
  constexpr uint32_t kComponents = (UINT32_C(1) << 24) - 1;
  if (!fetch.num_format || !(scale_bits & kComponents)) {
    return 0;
  }
  uint32_t bits = 0;
  if (fetch.aniso_filter == xenos::AnisoFilter::kDisabled) {
    bits |= kScaleBitsNoAnisotropy;
  }
  if (fetch.mip_filter != xenos::TextureFilter::kLinear ||
      fetch.mip_max_level <= fetch.mip_min_level) {
    bits |= kScaleBitsNoMipBlend;
  }
  return bits;
}

}  // namespace rex::graphics::texture_util
