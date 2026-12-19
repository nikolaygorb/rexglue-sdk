/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    2026 - Ported for the ReXGlue fork
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include <rex/graphics/xenos.h>

namespace rex::graphics {

// The physical address an EVENT_WRITE_SHD (VS / PS done fence) writes to.
//
// The packet's address is usually physical. An address above 0x1FFFFFFF inside
// the writeback range the guest programmed (WRITEBACK_START, WRITEBACK_SIZE;
// D3D sets 0xC0000000 and a small size) is an offset into the GPU writeback
// window, virtual 0x7F000000-0x7FFFFFFF, which maps the first 16 MiB of
// physical memory: the offset is the physical address written. Before the
// guest programs the range (start 0), and outside it, the address is taken as
// physical as every other GPU write is (the low 29 bits).
//
// With the range at 0xC0000000 both give the same address; they differ for a
// range at any other base, where the low 29 bits would write past the fence.
//
// canary 911055c44 (writeback range), edge 25d302118 (offset below 16 MiB).
constexpr uint32_t EventWriteShdPhysicalAddress(uint32_t address, uint32_t writeback_start,
                                                uint32_t writeback_size) {
  constexpr uint32_t kPhysicalMask = 0x1FFFFFFF;
  constexpr uint32_t kWritebackWindowSize = 0x01000000;
  if (address > kPhysicalMask && writeback_start != 0) {
    uint32_t offset = address - writeback_start;
    if (offset < writeback_size && offset < kWritebackWindowSize) {
      return offset;
    }
  }
  return address & kPhysicalMask;
}

struct EventWriteExtData {
  uint32_t address;
  std::array<uint32_t, 3> words;
};

// GPU_SCREENEXTENT consists of six 16-bit values, with GPUENDIAN acting on
// each pair as a little-endian dword. Reject the entire report if it would
// run beyond physical memory; masking the individual stores would wrap it.
inline std::optional<EventWriteExtData> EncodeEventWriteExt(
    uint32_t operand, const std::array<uint16_t, 6>& extents) {
  EventWriteExtData data{};
  data.address = operand & 0x1FFFFFFC;
  if (data.address > 0x20000000u - sizeof(data.words)) {
    return std::nullopt;
  }
  const auto endian = static_cast<xenos::Endian>(operand & 3);
  for (uint32_t i = 0; i < data.words.size(); ++i) {
    data.words[i] = xenos::GpuSwap(uint32_t(extents[i * 2]) |
                                      (uint32_t(extents[i * 2 + 1]) << 16),
                                  endian);
  }
  return data;
}

}  // namespace rex::graphics
