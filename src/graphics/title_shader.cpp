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
#include <chrono>
#include <mutex>

#include <rex/cvar.h>
#include <rex/graphics/shader_hold.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/thread.h>
#include <rex/types.h>

REXCVAR_DEFINE_INT32(loading_hold_for_shaders_ms, 15000, "GPU",
                     "The longest a loading screen stays for the shaders of the level being "
                     "compiled, in milliseconds, in games that support it. Zero: never.")
    .range(0, 60000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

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

// Words of a pixel shader's part of the header.
constexpr uint32_t kProgramCntl = 2;
constexpr uint32_t kContextMisc = 3;
constexpr uint32_t kInterpolatorCntl = 6;
// Of the first kits: the part is at the sum of two words of the header.
constexpr uint32_t kOldPartBase = 4;
constexpr uint32_t kOldPartOffset = 5;
constexpr uint32_t kOldProgramCntl = 0;
constexpr uint32_t kOldContextMisc = 1;
constexpr uint32_t kOldInterpolatorCntl = 6;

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
      out = ContainedShader{pixel, offset, size, std::nullopt};
    }
  };
  // part: index of its first word.
  auto add_registers = [&](size_t part, uint32_t program_cntl, uint32_t context_misc,
                           uint32_t interpolator_cntl) {
    if (pixel && shaders[0] && part < header.size() && interpolator_cntl < header.size() - part) {
      shaders[0]->pixel_registers = CreatedPixelShaderRegisters{
          word(part + program_cntl), word(part + context_misc), word(part + interpolator_cntl)};
    }
  };
  if ((flags & kMagicMask) == kOldMagic) {
    add(shaders[0], 0, microcode_size);
    add_registers((size_t(word(kOldPartBase)) + word(kOldPartOffset)) / 4, kOldProgramCntl,
                  kOldContextMisc, kOldInterpolatorCntl);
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
  add_registers(word(kFirstShader) / 4, kProgramCntl, kContextMisc, kInterpolatorCntl);
  if (!pixel && (flags & kTwoShadersFlag)) {
    add_at(shaders[1], kSecondShader);
  }
  return shaders;
}

void OnShaderCreated(uint32_t container, uint32_t microcode, bool drawn_soon) {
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
      graphics->PrepareShader(
          {shader->pixel,
           {reinterpret_cast<const uint32_t*>(code + shader->offset), shader->size / 4},
           drawn_soon ? shader->pixel_registers : std::nullopt});
    }
  }
}

void OnShaderCreated(uint32_t container) {
  if (const auto* header = REX_KERNEL_MEMORY()->TranslateVirtual<const uint32_t*>(container)) {
    OnShaderCreated(container, container + rex::byte_swap(header[kHeaderSize]));
  }
}

bool HoldLoadingForShaders() {
  Runtime* runtime = Runtime::instance();
  system::IGraphicsSystem* graphics = runtime ? runtime->graphics_system() : nullptr;
  const std::chrono::milliseconds max_hold(REXCVAR_GET(loading_hold_for_shaders_ms));
  if (!graphics || max_hold.count() <= 0) {
    return false;
  }
  static std::mutex mutex;
  static ShaderHold hold;
  static bool held = false;
  std::lock_guard<std::mutex> lock(mutex);
  const uint32_t pending = graphics->AwaitedShaderWork();
  const bool hold_now = hold.Update(ShaderHold::Clock::now(), pending, max_hold);
  if (held && !hold_now) {
    REXGPU_INFO("The loading screen stayed {} ms for shaders, {} left", hold.held().count(),
                pending);
  }
  held = hold_now;
  return hold_now;
}

void AwaitShadersOfLoading() {
  while (HoldLoadingForShaders()) {
    rex::thread::Sleep(std::chrono::milliseconds(4));
  }
}

}  // namespace rex::graphics::title
