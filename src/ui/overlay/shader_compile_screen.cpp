/**
 * @file        ui/overlay/shader_compile_screen.cpp
 * @brief       Shader compilation screen. See shader_compile_screen.h.
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/overlay/shader_compile_screen.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include <imgui.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/shader_compile_gate.h>

REXCVAR_DEFINE_BOOL(ui_shader_compile_screen, true, "UI",
                    "Hold the game's start until the shaders and pipelines stored in earlier "
                    "runs are made, with a progress screen when that takes longer than a moment. "
                    "Off: they are made in the background while the game starts")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(ui_shader_compile_screen_delay_ms, 750, "UI",
                     "How long making the stored shaders may take, in milliseconds, before "
                     "ui_shader_compile_screen shows its progress. 0: shown at every start, for "
                     "half a second at least")
    .range(0, 10000)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::ui {

namespace {
// Between the text's sizes on 720p and 2160p screens, which it is scaled to.
constexpr float kFontPixels = 56.0f;
// Of the screen's height.
constexpr float kTextHeight = 0.034f;
constexpr float kBarHeight = 0.028f;
constexpr float kBarGap = 0.05f;
// Of its width.
constexpr float kBarWidth = 0.9f;
// A key still held from starting the game isn't a skip.
constexpr float kSkipAfterSeconds = 0.5f;
}  // namespace

bool IsShaderCompileScreenEnabled() {
  return REXCVAR_GET(ui_shader_compile_screen);
}

std::chrono::milliseconds GetShaderCompileScreenDelay() {
  return std::chrono::milliseconds(REXCVAR_GET(ui_shader_compile_screen_delay_ms));
}

ImFont* AddShaderCompileScreenFont(ImFontAtlas* atlas) {
  // Latin, and Cyrillic for translated labels: the atlas stays small.
  static const ImWchar kGlyphRanges[] = {0x0020, 0x00FF, 0x0401, 0x0401, 0x0410,
                                         0x044F, 0x0451, 0x0451, 0};
  ImFontConfig config;
  config.OversampleH = 2;
  config.OversampleV = 1;
  for (const std::filesystem::path& path : GetOverlayFontPaths()) {
    std::error_code error_code;
    if (!std::filesystem::is_regular_file(path, error_code)) {
      continue;
    }
    if (ImFont* font = atlas->AddFontFromFileTTF(rex::path_to_utf8(path).c_str(), kFontPixels,
                                                 &config, kGlyphRanges)) {
      return font;
    }
  }
  return nullptr;
}

ShaderCompileScreenDialog::ShaderCompileScreenDialog(
    ImGuiDrawer* drawer, std::shared_ptr<ShaderCompileScreenState> state, ImFont* font)
    : ImGuiDialog(drawer), state_(std::move(state)), font_(font) {}

ShaderCompileScreenDialog::~ShaderCompileScreenDialog() = default;

void ShaderCompileScreenDialog::OnDraw(ImGuiIO& io) {
  // The first frame's time is since the drawer last drew anything.
  const float dt = std::clamp(io.DeltaTime, 0.0f, 0.1f);
  seconds_ += dt;
  const uint32_t total = state_->total.load(std::memory_order_relaxed);
  const uint32_t done = state_->done.load(std::memory_order_relaxed);
  bar_ = AdvanceShaderCompileBar(bar_, done, total, dt);
  if (seconds_ >= kSkipAfterSeconds &&
      (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_Space, false) ||
       ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
    state_->skip.store(true, std::memory_order_relaxed);
  }

  const ShaderCompileScreenStyle& s = imgui_drawer()->style().shader_compile_screen;
  const char* label = s.label ? s.label : "Shader compilation...";
  const ImVec2 screen = io.DisplaySize;
  ImDrawList* draw_list = ImGui::GetForegroundDrawList();
  draw_list->AddRectFilled(ImVec2(0.0f, 0.0f), screen, ImGui::GetColorU32(s.background));

  ImFont* font = font_ ? font_ : ImGui::GetFont();
  const float text_height = std::max(std::floor(screen.y * kTextHeight), 10.0f);
  const std::string text = FormatShaderCompileText(label, done, total);
  // Placed by the widest it gets, so it doesn't move as the number grows.
  const std::string widest = FormatShaderCompileText(label, total, total);
  const ImVec2 size = font->CalcTextSizeA(text_height, screen.x, 0.0f, widest.c_str());
  ImVec4 color = s.text;
  color.w *= ShaderCompilePulse(seconds_);
  const float text_y = std::floor((screen.y - size.y) * 0.5f);
  draw_list->AddText(font, text_height, ImVec2(std::floor((screen.x - size.x) * 0.5f), text_y),
                     ImGui::GetColorU32(color), text.c_str());

  const float bar_height = std::max(std::floor(screen.y * kBarHeight), 6.0f);
  const float bar_left = std::floor(screen.x * (1.0f - kBarWidth) * 0.5f);
  const float bar_right = std::floor(screen.x - bar_left);
  const float bar_top = std::floor(text_y + size.y + screen.y * kBarGap);
  draw_list->AddRectFilled(ImVec2(bar_left, bar_top), ImVec2(bar_right, bar_top + bar_height),
                           ImGui::GetColorU32(s.bar_background));
  if (bar_ > 0.0f) {
    draw_list->AddRectFilled(
        ImVec2(bar_left, bar_top),
        ImVec2(bar_left + (bar_right - bar_left) * bar_, bar_top + bar_height),
        ImGui::GetColorU32(s.bar));
  }
}

}  // namespace rex::ui
