#pragma once
/**
 * @file        rex/kernel/random_bytes.h
 * @brief       The random bytes titles ask the system for (XNetRandom,
 *              XeCryptRandom)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>

namespace rex::kernel {

/// Fills `out` from the host's random source, so nothing repeats from one
/// start to the next. Titles ask for a few bytes (a seed, a nonce, a GUID),
/// so there is no generator to seed and share. Safe on any thread.
inline void FillRandomBytes(std::span<uint8_t> out) {
  if (out.empty()) {
    return;
  }
  std::random_device random;
  while (!out.empty()) {
    const uint32_t value = random();
    const size_t count = std::min(out.size(), sizeof(value));
    std::memcpy(out.data(), &value, count);
    out = out.subspan(count);
  }
}

}  // namespace rex::kernel
