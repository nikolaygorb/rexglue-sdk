#pragma once
/**
 * @file        rex/graphics/util/pipeline_wait.h
 * @brief       Bounded wait for a pipeline still being created in the
 *              background (async_pipeline_wait_ms), shared by the Vulkan and
 *              Direct3D 12 command processors
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *              Ported for the ReXGlue fork from DPRecomp (pso_missing_policy)
 *              and ForzaHorizon1-ReImagined SDK patch 0051.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <thread>
#include <utility>

namespace rex::graphics {

// A budget that waits until the creation ends (created or failed): for draws
// that may never be redone, whose result a skip would leave wrong (memexport,
// small surfaces kept past the frame; xenia-canary f9431eb95).
inline constexpr int32_t kPipelineWaitUntilCreated = std::numeric_limits<int32_t>::max();

// The budget for a draw: until created when a skip would lose data, otherwise
// async_pipeline_wait_ms.
inline int32_t PipelineWaitBudgetMs(bool must_not_skip, int32_t async_pipeline_wait_ms) {
  return must_not_skip ? kPipelineWaitUntilCreated : async_pipeline_wait_ms;
}

// The caller holds the queue lock. Removing the exact request gives ownership
// to the waiting draw, without also compiling unrelated queued pipelines.
template <typename Queue, typename Entry>
std::optional<typename Queue::value_type> TakeQueuedPipelineJob(Queue& queue, Entry* entry) {
  auto it = std::find_if(queue.begin(), queue.end(),
                        [entry](const auto& job) { return job.entry == entry; });
  if (it == queue.end()) return std::nullopt;
  auto job = std::move(*it);
  queue.erase(it);
  return job;
}

// The caller holds the queue lock. After the jobs of the same rank or a lower
// one, before the rest: the first guess for every shader comes before the
// second for any.
template <typename Queue>
void QueuePipelineJobByRank(Queue& queue, typename Queue::value_type job) {
  auto it = std::upper_bound(queue.begin(), queue.end(), job.rank,
                             [](const auto rank, const auto& other) { return rank < other.rank; });
  queue.insert(it, std::move(job));
}

// Polls is_ready (a pipeline appeared, or its creation ended) every 100
// microseconds until it returns true or budget_ms have passed. Returns its last
// result; with a budget of 0 or less it is checked only once. A draw whose
// pipeline is still missing afterwards is skipped as before.
template <typename IsReady>
bool WaitForPipelineCreation(IsReady&& is_ready, int32_t budget_ms) {
  if (is_ready()) {
    return true;
  }
  if (budget_ms <= 0) {
    return false;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
  do {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    if (is_ready()) {
      return true;
    }
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

}  // namespace rex::graphics
