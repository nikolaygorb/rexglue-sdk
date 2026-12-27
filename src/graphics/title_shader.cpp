/**
 * @file        graphics/title_shader.cpp
 * @brief       Shaders a title creates, told to the renderer before they are drawn
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/title_shader.h>

#include <algorithm>

#include <rex/runtime.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

namespace rex::graphics::title {
namespace {

// Words of a container's header.
constexpr uint32_t kFlags = 0;
constexpr uint32_t kHeaderSize = 1;
constexpr uint32_t kMicrocodeSize = 2;
constexpr uint32_t kFirstShader = 6;
constexpr uint32_t kSecondShader = 8;

constexpr uint32_t kMagicMask = 0xFFFFFF00;
constexpr uint32_t kMagic = 0x102A1100;
// Of the first development kits: the microcode is the shader, nothing else.
constexpr uint32_t kOldMagic = 0x102A0E00;
constexpr uint32_t kVertexFlag = 0x01;
constexpr uint32_t kTwoShadersFlag = 0x20;

constexpr uint32_t kMaxHeaderSize = 1u << 16;
constexpr uint32_t kMaxMicrocodeSize = 1u << 20;

template <typename T>
const T* Translate(memory::Memory& memory, uint32_t address, uint32_t size) {
  return memory.QueryRangeAccess(address, size) == memory::PageAccess::kNoAccess
             ? nullptr
             : memory.TranslateVirtual<const T*>(address);
}

}  // namespace

ContainedShaders FindContainedShaders(std::span<const uint32_t> header) {
  ContainedShaders shaders;
  if (header.size() <= kSecondShader) {
    return shaders;
  }
  auto word = [&](size_t index) { return rex::byte_swap(header[index]); };
  const uint32_t flags = word(kFlags), microcode_size = word(kMicrocodeSize);
  const bool pixel = !(flags & kVertexFlag);
  auto add = [&](std::optional<ContainedShader>& out, uint32_t offset, uint32_t size) {
    if (size && !(size % 12) && offset <= microcode_size && size <= microcode_size - offset) {
      out = ContainedShader{pixel, offset, size};
    }
  };
  if ((flags & kMagicMask) == kOldMagic) {
    add(shaders[0], 0, microcode_size);
    return shaders;
  }
  if ((flags & kMagicMask) != kMagic) {
    return shaders;
  }
  auto add_at = [&](std::optional<ContainedShader>& out, uint32_t place) {
    const size_t index = word(place) / 4;
    if (index + 1 < header.size()) {
      add(out, word(index), word(index + 1));
    }
  };
  add_at(shaders[0], kFirstShader);
  if (!pixel && (flags & kTwoShadersFlag)) {
    add_at(shaders[1], kSecondShader);
  }
  return shaders;
}

void OnShaderCreated(uint32_t container, uint32_t microcode) {
  Runtime* runtime = Runtime::instance();
  system::IGraphicsSystem* graphics = runtime ? runtime->graphics_system() : nullptr;
  if (!graphics) {
    return;
  }
  memory::Memory& memory = *runtime->memory();
  constexpr uint32_t kMinHeaderSize = (kSecondShader + 1) * 4;
  const auto* header = Translate<uint32_t>(memory, container, kMinHeaderSize);
  if (!header) {
    return;
  }
  const uint32_t header_size = rex::byte_swap(header[kHeaderSize]);
  const uint32_t microcode_size = rex::byte_swap(header[kMicrocodeSize]);
  if (header_size < kMinHeaderSize || header_size > kMaxHeaderSize || !microcode_size ||
      microcode_size > kMaxMicrocodeSize || !Translate<uint32_t>(memory, container, header_size)) {
    return;
  }
  const auto* code = Translate<uint8_t>(memory, microcode, microcode_size);
  if (!code) {
    return;
  }
  for (const auto& shader : FindContainedShaders({header, header_size / 4})) {
    if (shader) {
      graphics->PrepareShader(shader->pixel,
                              reinterpret_cast<const uint32_t*>(code + shader->offset),
                              shader->size / 4);
    }
  }
}

void OnShaderCreated(uint32_t container) {
  if (const auto* header = REX_KERNEL_MEMORY()->TranslateVirtual<const uint32_t*>(container)) {
    OnShaderCreated(container, container + rex::byte_swap(header[kHeaderSize]));
  }
}

}  // namespace rex::graphics::title
