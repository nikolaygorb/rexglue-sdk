/**
 * @file        kernel/guest_fd_set_test.cpp
 * @brief       Tests for the fd_set titles pass to select
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <vector>

#include <rex/kernel/xam/guest_fd_set.h>
#include <rex/types.h>

using rex::kernel::xam::x_fd_set;

namespace {

// A set in guest memory: the count, then the handles.
struct GuestSet {
  std::array<rex::be<uint32_t>, 101> words{};

  explicit GuestSet(const std::vector<uint32_t>& handles) {
    words[0] = uint32_t(handles.size());
    for (size_t i = 0; i < handles.size(); ++i) {
      words[i + 1] = handles[i];
    }
  }
  x_fd_set& set() { return *reinterpret_cast<x_fd_set*>(words.data()); }
  uint32_t word(size_t index) const { return words[index]; }
};

std::vector<uint32_t> Handles(uint32_t count) {
  std::vector<uint32_t> handles;
  for (uint32_t i = 0; i < count; ++i) {
    handles.push_back(0xF8000000 + i * 4);
  }
  return handles;
}

}  // namespace

TEST_CASE("A title's fd_set is read to its count", "[net]") {
  GuestSet guest({0xF8000004, 0xF8000008});
  guest.words[3] = 0xF800000C;  // Past the count.
  CHECK(guest.set().handles().size() == 2);
  CHECK(guest.set().Contains(0xF8000004));
  CHECK(guest.set().Contains(0xF8000008));
  CHECK_FALSE(guest.set().Contains(0xF800000C));

  // A title built with a larger FD_SETSIZE.
  GuestSet large(Handles(100));
  CHECK(large.set().handles().size() == 100);
  CHECK(large.set().Contains(0xF8000000 + 99 * 4));

  // Only the count's low 16 bits.
  guest.words[0] = 0x00010001;
  CHECK(guest.set().handles().size() == 1);
  guest.words[0] = 0;
  CHECK(guest.set().handles().empty());
  CHECK_FALSE(guest.set().Contains(0xF8000004));
}

TEST_CASE("Ready handles go back to the title once each", "[net]") {
  GuestSet guest({4, 8, 4, 12});
  guest.set().StoreReady(std::vector<uint32_t>{4, 4, 12});
  CHECK(guest.word(0) == 2);
  CHECK(guest.word(1) == 4);
  CHECK(guest.word(2) == 12);

  guest.set().StoreReady({});
  CHECK(guest.word(0) == 0);
  CHECK_FALSE(guest.set().Contains(4));

  // 64 of them at most; the title's other handles stay in memory.
  const auto handles = Handles(100);
  GuestSet large(handles);
  large.set().StoreReady(handles);
  CHECK(large.word(0) == 64);
  CHECK(large.word(64) == handles[63]);
  CHECK(large.word(65) == handles[64]);
}
