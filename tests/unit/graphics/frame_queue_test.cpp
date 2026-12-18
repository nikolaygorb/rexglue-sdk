/**
 * @file        graphics/frame_queue_test.cpp
 * @brief       Automatic and explicit frame queue depths
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/frame_queue.h>

using rex::graphics::FrameQueueDepth;

TEST_CASE("Automatic frame queue depth follows the GPU type", "[graphics][frame_queue]") {
  // 0 (automatic) and negative values: 1 on an integrated GPU, 2 otherwise.
  STATIC_REQUIRE(FrameQueueDepth(0, true, false, 3) == 1);
  STATIC_REQUIRE(FrameQueueDepth(0, false, false, 3) == 2);
  STATIC_REQUIRE(FrameQueueDepth(-1, false, false, 3) == 2);
}

TEST_CASE("Explicit frame queue depths are kept within the ring", "[graphics][frame_queue]") {
  for (bool integrated : {false, true}) {
    CHECK(FrameQueueDepth(1, integrated, false, 3) == 1);
    CHECK(FrameQueueDepth(2, integrated, false, 3) == 2);
    CHECK(FrameQueueDepth(3, integrated, false, 3) == 3);
    CHECK(FrameQueueDepth(4, integrated, false, 3) == 3);
  }
  // A smaller ring caps every choice, and an empty one still allows a frame.
  CHECK(FrameQueueDepth(3, false, false, 2) == 2);
  CHECK(FrameQueueDepth(0, false, false, 1) == 1);
  CHECK(FrameQueueDepth(0, false, false, 0) == 1);
}

TEST_CASE("Frame generation always queues two frames", "[graphics][frame_queue]") {
  for (int32_t setting : {0, 1, 2, 3}) {
    for (bool integrated : {false, true}) {
      CHECK(FrameQueueDepth(setting, integrated, true, 3) == 2);
    }
  }
}
