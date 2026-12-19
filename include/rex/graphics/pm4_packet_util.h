/**
 * @file        graphics/pm4_packet_util.h
 * @brief       Bounds and decoding helpers for PM4 packets
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include <rex/graphics/xenos.h>
#include <rex/memory/ring_buffer.h>

namespace rex::graphics {

// Indirect buffers are read through a single raw physical view. A packet
// spanning its end must be rejected before hashing or reading the buffer.
constexpr bool IsValidIndirectBufferRange(uint32_t address, uint32_t dword_count) {
  constexpr uint32_t kPhysicalSize = 0x20000000u;
  return !(address & 3) && address < kPhysicalSize &&
         dword_count <= (kPhysicalSize - address) / sizeof(uint32_t);
}

inline bool SkipPm4Payload(memory::RingBuffer& reader, uint32_t count) {
  if (count > reader.read_count() / sizeof(uint32_t)) {
    return false;
  }
  reader.AdvanceRead(count * sizeof(uint32_t));
  return true;
}

// Registers whose value is synthesized rather than stored in the register
// file. Both CPU MMIO and CP register reads use these same values.
template <typename GetDisplaySize>
std::optional<uint32_t> ReadSpecialGpuRegister(uint32_t index,
                                               GetDisplaySize&& get_display_size) {
  switch (index) {
    case 0x0F00:  // RB_EDRAM_TIMING
      return 0x08100748;
    case 0x0F01:  // RB_BC_CONTROL
      return 0x0000200E;
    case 0x0F2D:  // RB_HSIO_INTERFACE_ALIGNER_VALUE
      return 0x00BBBBBB;
    case 0x1951:  // Vblank interrupt status
      return 1;
    case 0x194C:  // R500_D1MODE_V_COUNTER
    case 0x1961: {  // AVIVO_D1MODE_VIEWPORT_SIZE
      const auto [width, height] = get_display_size();
      const uint32_t viewport_height = std::min(height, 0x0FFFu);
      if (index == 0x194C) {
        return viewport_height;
      }
      return (std::min(width, 0x0FFFu) << 16) | viewport_height;
    }
    default:
      return std::nullopt;
  }
}

struct Pm4Wait {
  uint32_t address;
  uint32_t reference;
  uint32_t mask;
  uint32_t interval;
  uint32_t function;
  bool is_memory;

  constexpr bool Matches(uint32_t value) const {
    value &= mask;
    switch (function) {
      case 0: return false;
      case 1: return value < reference;
      case 2: return value <= reference;
      case 3: return value == reference;
      case 4: return value != reference;
      case 5: return value >= reference;
      case 6: return value > reference;
      case 7: return true;
      default: return false;
    }
  }
};

// Decode only after validating the complete payload. The short register
// packets have an implicit comparison function and 15-bit register field.
inline std::optional<Pm4Wait> DecodePm4Wait(memory::RingBuffer& reader,
                                           uint32_t opcode, uint32_t count) {
  const bool full = opcode == xenos::PM4_WAIT_REG_MEM;
  if ((!full && opcode != xenos::PM4_WAIT_REG_EQ && opcode != xenos::PM4_WAIT_REG_GTE) ||
      (full ? count != 5 : count < 4) ||
      count > reader.read_count() / sizeof(uint32_t)) {
    return std::nullopt;
  }
  const uint32_t info = full ? reader.ReadAndSwap<uint32_t>()
                             : (opcode == xenos::PM4_WAIT_REG_EQ ? 3u : 5u);
  Pm4Wait wait{reader.ReadAndSwap<uint32_t>(), reader.ReadAndSwap<uint32_t>(),
               reader.ReadAndSwap<uint32_t>(), reader.ReadAndSwap<uint32_t>(), info & 7,
               (info & 0x10) != 0};
  if (!full) {
    wait.address &= 0x7FFF;
    wait.interval &= 0xFFFF;
    reader.AdvanceRead((count - 4) * sizeof(uint32_t));
  }
  return wait;
}

}  // namespace rex::graphics
