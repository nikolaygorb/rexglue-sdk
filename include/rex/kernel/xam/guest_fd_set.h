/**
 * @file        rex/kernel/xam/guest_fd_set.h
 * @brief       Winsock's fd_set as titles lay it out (NetDll_select)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

#include <rex/types.h>

namespace rex::kernel::xam {

// The handles follow the count: 64 of them with the default FD_SETSIZE, more in
// a title built with a larger one. The console reads the count's low 16 bits
// (xenia-edge c7cdf91be).
struct x_fd_set {
  // What the console writes back at most.
  static constexpr uint32_t kMaxStored = 64;

  rex::be<uint32_t> fd_count;

  std::span<const rex::be<uint32_t>> handles() const {
    return {reinterpret_cast<const rex::be<uint32_t>*>(this + 1), fd_count & 0xFFFFu};
  }

  bool Contains(uint32_t handle) const {
    return std::ranges::any_of(handles(), [&](uint32_t other) { return other == handle; });
  }

  // Writes the ready handles, taken from this set, back: each once.
  void StoreReady(std::span<const uint32_t> ready) {
    auto* stored = reinterpret_cast<rex::be<uint32_t>*>(this + 1);
    uint32_t count = 0;
    for (uint32_t handle : ready) {
      if (count == kMaxStored) {
        break;
      }
      if (std::none_of(stored, stored + count,
                       [&](uint32_t other) { return other == handle; })) {
        stored[count++] = handle;
      }
    }
    fd_count = count;
  }
};
static_assert(sizeof(x_fd_set) == 4);

}  // namespace rex::kernel::xam
