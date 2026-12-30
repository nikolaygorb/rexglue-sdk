/**
 * @file        graphics/title_shader.h
 * @brief       Shaders a title creates, told to the renderer before they are drawn
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <rex/graphics/created_shader.h>
#include <rex/hook.h>

namespace rex::graphics::title {

// A shader in the container Direct3D creates shaders from: the header, whose
// size it has, then the microcode, which may hold more than the shader.
struct ContainedShader {
  bool pixel;
  // From the start of the microcode, bytes.
  uint32_t offset;
  uint32_t size;
  // Of a pixel shader, if the header has them.
  std::optional<CreatedPixelShaderRegisters> pixel_registers;
};

// The shaders of a container by its header (big-endian words, as many as it
// has at most): two for a vertex shader with a second one for predicated
// tiling. None when it isn't a container.
using ContainedShaders = std::array<std::optional<ContainedShader>, 2>;
ContainedShaders FindContainedShaders(std::span<const uint32_t> header);

// For a title's hooks on Direct3D's shader creation: `container` is the guest
// address of the header, `microcode` that of the microcode it is for (after
// the header in a whole container). To be called before a vertex declaration
// is written into the shader. The renderer makes the stored pipelines of the
// shader, or compiles a new pixel shader alone, in the background instead of at
// its first draw. Any thread.
// drawn_soon: false in a title that creates all it has at once, for no more
// than the stored pipelines; to be told again once a material with it is loaded.
void OnShaderCreated(uint32_t container, uint32_t microcode, bool drawn_soon = true);
// The microcode right after the header.
void OnShaderCreated(uint32_t container);

// Direct3D's shader objects of most kits (XGSetVertexShader / XGSetPixelShader
// initialize them) have the header after their own fields.
inline constexpr uint32_t kVertexShaderHeaderOffset = 872;
inline constexpr uint32_t kPixelShaderHeaderOffset = 40;
inline void OnShaderInitialized(bool pixel, uint32_t object, uint32_t microcode,
                                bool drawn_soon = true) {
  OnShaderCreated(object + (pixel ? kPixelShaderHeaderOffset : kVertexShaderHeaderOffset),
                  microcode, drawn_soon);
}

// For a title's hooks on the end of its loading, behind the loading screen:
// whether shaders created so far are still being made and the screen should
// stay for them, up to loading_hold_for_shaders_ms. To be asked again every
// frame while true, only where the title would go on otherwise. Any thread.
bool HoldLoadingForShaders();
// The same for a loading function on its own thread: returns once the title may
// go on.
void AwaitShadersOfLoading();

}  // namespace rex::graphics::title

// Hooks the title's functions that initialize shader objects,
// (object, microcode) both: every way a title creates shaders ends in them.
#define REX_TITLE_SHADER_HOOKS(vertex_name, pixel_name)                                   \
  REX_EXTERN(__imp__##vertex_name);                                                       \
  REX_EXTERN(__imp__##pixel_name);                                                        \
  REX_HOOK_RAW(vertex_name) {                                                             \
    rex::graphics::title::OnShaderInitialized(false, ctx.r3.u32, ctx.r4.u32);             \
    __imp__##vertex_name(ctx, base);                                                      \
  }                                                                                       \
  REX_HOOK_RAW(pixel_name) {                                                              \
    rex::graphics::title::OnShaderInitialized(true, ctx.r3.u32, ctx.r4.u32);              \
    __imp__##pixel_name(ctx, base);                                                       \
  }
