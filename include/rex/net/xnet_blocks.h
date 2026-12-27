#pragma once
/**
 * @file        rex/net/xnet_blocks.h
 * @brief       The guest blocks XNet hands to the title for it to release
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace rex::net {

// XNetQosRelease and XNetDnsRelease free only what the matching lookup gave out
// (xenia-edge b9ef15107): a title may pass an address of its own, or release a
// block twice, and another allocation would be freed.
class XNetBlocks {
 public:
  enum class Kind : uint8_t { kQos, kDns };

  void Add(Kind kind, uint32_t guest_address) {
    if (!guest_address) {
      return;
    }
    std::lock_guard lock(mutex_);
    blocks_[guest_address] = kind;
  }

  // Forgets the block; false when no block of this kind was given out there.
  bool Remove(Kind kind, uint32_t guest_address) {
    std::lock_guard lock(mutex_);
    const auto found = blocks_.find(guest_address);
    if (found == blocks_.end() || found->second != kind) {
      return false;
    }
    blocks_.erase(found);
    return true;
  }

 private:
  std::mutex mutex_;
  std::unordered_map<uint32_t, Kind> blocks_;
};

}  // namespace rex::net
