/**
 * @file        kernel/random_bytes_test.cpp
 * @brief       Random bytes for XNetRandom and XeCryptRandom: the whole buffer
 *              and nothing else, different every time
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/kernel/random_bytes.h>

using rex::kernel::FillRandomBytes;

TEST_CASE("Random bytes stay inside the buffer", "[kernel][random]") {
  for (size_t size = 0; size <= 9; ++size) {
    CAPTURE(size);
    std::array<uint8_t, 16> buffer;
    buffer.fill(0xBB);
    FillRandomBytes(std::span(buffer).subspan(3, size));
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 3, [](uint8_t b) { return b == 0xBB; }));
    CHECK(
        std::all_of(buffer.begin() + 3 + size, buffer.end(), [](uint8_t b) { return b == 0xBB; }));
  }
  FillRandomBytes({});  // no buffer
}

TEST_CASE("Every byte of the buffer is random", "[kernel][random]") {
  // Sizes titles use, and one that is not a multiple of 4. A byte that never
  // changes in 64 fills is not written (chance of a false alarm: 2^-504 each).
  for (const size_t size : {1, 2, 4, 7, 8, 16}) {
    CAPTURE(size);
    std::vector<uint8_t> first(size), next(size);
    std::vector<bool> changed(size);
    FillRandomBytes(first);
    for (int i = 0; i < 63; ++i) {
      FillRandomBytes(next);
      for (size_t b = 0; b < size; ++b) {
        changed[b] = changed[b] || next[b] != first[b];
      }
    }
    CHECK(std::all_of(changed.begin(), changed.end(), [](bool c) { return c; }));
  }
}

TEST_CASE("Random bytes take every value and do not repeat", "[kernel][random]") {
  std::vector<uint8_t> a(65536), b(65536);
  FillRandomBytes(a);
  FillRandomBytes(b);
  CHECK(a != b);
  std::array<uint32_t, 256> count{};
  for (const uint8_t value : a) {
    ++count[value];
  }
  // 256 of each expected, standard deviation 16.
  CHECK(*std::min_element(count.begin(), count.end()) > 64);
  CHECK(*std::max_element(count.begin(), count.end()) < 512);
}
