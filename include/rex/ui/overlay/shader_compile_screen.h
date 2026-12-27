/**
 * @file        ui/overlay/shader_compile_screen.h
 * @brief       Full-screen shader compilation progress before the title starts
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

#include <rex/ui/imgui_dialog.h>

struct ImFont;
struct ImFontAtlas;

namespace rex::ui {

// ui_shader_compile_screen.
bool IsShaderCompileScreenEnabled();
// ui_shader_compile_screen_delay_ms.
std::chrono::milliseconds GetShaderCompileScreenDelay();

// A large smooth font for the screen, from the overlays' font files; null when
// there is none (the overlays' own font is used, scaled). While the drawer sets
// its fonts up.
ImFont* AddShaderCompileScreenFont(ImFontAtlas* atlas);

// Between the thread that waits for the shaders and the UI thread.
struct ShaderCompileScreenState {
  std::atomic<uint32_t> done{0};
  std::atomic<uint32_t> total{0};
  // The storage is read (InitializeShaderStorage's callback).
  std::atomic<bool> loaded{false};
  // The player asked to start now.
  std::atomic<bool> skip{false};
  // The wait is over, or the app closes: no screen from now on.
  std::atomic<bool> closed{false};
};

// Black, the text and the progress bar. Drawn over everything, takes no mouse
// input; Enter, Space or Escape skips the wait.
class ShaderCompileScreenDialog final : public ImGuiDialog {
 public:
  ShaderCompileScreenDialog(ImGuiDrawer* drawer, std::shared_ptr<ShaderCompileScreenState> state,
                            ImFont* font);
  ~ShaderCompileScreenDialog() override;

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  std::shared_ptr<ShaderCompileScreenState> state_;
  ImFont* font_;
  float seconds_ = 0.0f;
  float bar_ = 0.0f;
};

}  // namespace rex::ui
