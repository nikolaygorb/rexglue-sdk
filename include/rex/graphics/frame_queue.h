/**
 * @file        rex/graphics/frame_queue.h
 * @brief       How many frames the CPU may queue ahead of the GPU
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstdint>

namespace rex::graphics {

// The frame queue depth of vulkan_max_frames_in_flight and
// d3d12_max_frames_in_flight (`setting`), at most `ring_frames` (the
// renderer's resource ring). Only matters while the GPU is the limit; each
// queued frame is a frame of input latency then.
//
// - Frame generation: 2, whatever the setting. It holds a real frame back
//   already, and its pacing was qualified with two queued frames.
// - 0 (automatic): 1 on an integrated GPU, which shares memory bandwidth and
//   power with the CPU; deeper queues there deliver frames in uneven bursts
//   for little throughput. 2 on other GPUs: the same throughput as 3 with a
//   frame less latency.
// - 1 to 3: as set.
constexpr uint32_t FrameQueueDepth(int32_t setting, bool integrated_gpu, bool frame_generation,
                                   uint32_t ring_frames) {
  uint32_t depth;
  if (frame_generation) {
    depth = 2;
  } else if (setting > 0) {
    depth = uint32_t(setting);
  } else {
    depth = integrated_gpu ? 1 : 2;
  }
  return std::clamp(depth, uint32_t(1), std::max(ring_frames, uint32_t(1)));
}

}  // namespace rex::graphics
