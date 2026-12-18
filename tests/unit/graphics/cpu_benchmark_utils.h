/**
 * @file        graphics/cpu_benchmark_utils.h
 * @brief       Paired CPU timing for hidden benchmark test cases
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <string_view>

#include <catch2/benchmark/catch_optimizer.hpp>

namespace rex::testing::graphics {

// Measure adjacent baseline/candidate samples in alternating order so CPU
// frequency drift and scheduling noise affect both as similarly as possible.
template <typename Baseline, typename Candidate>
void MeasureCpuPair(std::string_view label, Baseline baseline, Candidate candidate) {
  constexpr size_t kSamples = 21;
  constexpr size_t kIterations = 200000;
  auto measure = [](auto& function) {
    auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < kIterations; ++i) {
      Catch::Benchmark::invoke_deoptimized(function);
    }
    auto elapsed = std::chrono::steady_clock::now() - start;
    return std::chrono::duration<double, std::nano>(elapsed).count() / kIterations;
  };
  std::array<double, kSamples> before{}, after{}, ratios{};
  // Warm both implementations before measuring.
  measure(baseline);
  measure(candidate);
  for (size_t i = 0; i < kSamples; ++i) {
    if (i & 1) {
      after[i] = measure(candidate);
      before[i] = measure(baseline);
    } else {
      before[i] = measure(baseline);
      after[i] = measure(candidate);
    }
    ratios[i] = after[i] / before[i];
  }
  std::sort(before.begin(), before.end());
  std::sort(after.begin(), after.end());
  std::sort(ratios.begin(), ratios.end());
  std::cout << label << ": median baseline " << before[kSamples / 2]
            << " ns, median candidate " << after[kSamples / 2]
            << " ns, median paired ratio " << ratios[kSamples / 2] << '\n';
}

}  // namespace rex::testing::graphics
