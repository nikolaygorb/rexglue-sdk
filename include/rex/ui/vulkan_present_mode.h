/**
 * @file        ui/vulkan_present_mode.h
 * @brief       The present mode of the Vulkan presenter's swapchain
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace rex::ui {

// VkPresentModeKHR's values, without Vulkan's headers (checked against them in
// vulkan_presenter.cpp).
enum class VulkanPresentMode : uint32_t {
  kImmediate = 0,
  kMailbox = 1,
  kFifo = 2,
  kFifoRelaxed = 3,
  kFifoLatestReady = 1000361000,
};

constexpr const char* GetVulkanPresentModeName(VulkanPresentMode mode) {
  switch (mode) {
    case VulkanPresentMode::kImmediate:
      return "immediate";
    case VulkanPresentMode::kMailbox:
      return "mailbox";
    case VulkanPresentMode::kFifo:
      return "FIFO";
    case VulkanPresentMode::kFifoRelaxed:
      return "FIFO relaxed";
    case VulkanPresentMode::kFifoLatestReady:
      return "FIFO latest ready";
  }
  return "other";
}

struct VulkanPresentModeSettings {
  // present_vsync: never a mode that tears.
  bool present_vsync = false;
  // vsync is on, and the window system may show an immediate present with
  // tearing: the modes that tear only if the player asked for them by name.
  bool avoid_tearing = false;
  // vulkan_allow_present_mode_*, and whether the player set the ones that tear.
  bool immediate = true;
  bool immediate_set = false;
  bool mailbox = true;
  bool fifo_relaxed = true;
  bool fifo_relaxed_set = false;
  // With the device feature it needs.
  bool fifo_latest_ready = false;
};

// As presentation is usually controlled by the GPU command processor, modes
// that acquire images quickly come first; the ones that tear also let variable
// refresh rate work where it's available. FIFO is always offered (Vulkan
// requires it), and comes last: it has the highest latency, and the UI thread
// presents with it instead of the thread that made the frame.
constexpr VulkanPresentMode GetVulkanPresentMode(std::span<const VulkanPresentMode> offered,
                                                 const VulkanPresentModeSettings& settings) {
  const auto is_offered = [offered](VulkanPresentMode mode) {
    return std::find(offered.begin(), offered.end(), mode) != offered.end();
  };
  const auto may_tear = [&settings](bool allowed, bool set) {
    return allowed && !settings.present_vsync && (!settings.avoid_tearing || set);
  };
  // Tearing for lower latency.
  if (may_tear(settings.immediate, settings.immediate_set) &&
      is_offered(VulkanPresentMode::kImmediate)) {
    return VulkanPresentMode::kImmediate;
  }
  // Dropping frames for lower latency, but no tearing.
  if (settings.mailbox && is_offered(VulkanPresentMode::kMailbox)) {
    return VulkanPresentMode::kMailbox;
  }
  // Limited to the refresh rate, but a late frame tears instead of making the
  // latency even worse.
  if (may_tear(settings.fifo_relaxed, settings.fifo_relaxed_set) &&
      is_offered(VulkanPresentMode::kFifoRelaxed)) {
    return VulkanPresentMode::kFifoRelaxed;
  }
  // Still limited to the refresh rate and without tearing, but when frames come
  // faster than the display shows them, the vblank takes the newest finished
  // one instead of the oldest queued: plain FIFO shows every frame, so a game
  // drawing at a rate that is not a divisor of the refresh rate gets a queue
  // that delays and drops frames irregularly.
  if (settings.fifo_latest_ready && is_offered(VulkanPresentMode::kFifoLatestReady)) {
    return VulkanPresentMode::kFifoLatestReady;
  }
  return VulkanPresentMode::kFifo;
}

// Presenting waits for the display's refresh by itself.
constexpr bool IsVulkanPresentModeFifo(VulkanPresentMode mode) {
  return mode == VulkanPresentMode::kFifo || mode == VulkanPresentMode::kFifoRelaxed ||
         mode == VulkanPresentMode::kFifoLatestReady;
}

}  // namespace rex::ui
