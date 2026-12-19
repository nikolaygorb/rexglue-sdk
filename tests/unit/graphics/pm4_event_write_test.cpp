/**
 * @file        graphics/pm4_event_write_test.cpp
 * @brief       PM4 event write packets in the disassembler: the cache flush
 *              done event (EVENT_WRITE_CFL) has EVENT_WRITE_SHD's layout
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <utility>

#include <rex/graphics/packet_disassembler.h>
#include <rex/graphics/pm4_packet_util.h>
#include <rex/graphics/xenos.h>

namespace {

using rex::graphics::PacketDisassembler;
using rex::graphics::PacketInfo;

constexpr uint32_t Type3(uint32_t opcode, uint32_t count) {
  return 0xC0000000u | ((count - 1) << 16) | (opcode << 8);
}

// The packet as the guest writes it: big-endian words.
std::array<uint8_t, 16> Packet(uint32_t opcode) {
  const uint32_t words[] = {Type3(opcode, 3), 0x00000014u, 0x1F000002u, 0x12345678u};
  std::array<uint8_t, 16> bytes{};
  for (size_t i = 0; i < 4; ++i) {
    for (size_t b = 0; b < 4; ++b) {
      bytes[i * 4 + b] = uint8_t(words[i] >> (24 - 8 * b));
    }
  }
  return bytes;
}

}  // namespace

TEST_CASE("PM4 EVENT_WRITE_CFL is a known packet with SHD's size", "[graphics][pm4]") {
  for (const auto& [opcode, name] :
       {std::pair{uint32_t(rex::graphics::xenos::PM4_EVENT_WRITE_SHD), "PM4_EVENT_WRITE_SHD"},
        std::pair{uint32_t(rex::graphics::xenos::PM4_EVENT_WRITE_CFL), "PM4_EVENT_WRITE_CFL"}}) {
    INFO(name);
    const auto bytes = Packet(opcode);
    PacketInfo info{};
    REQUIRE(PacketDisassembler::DisasmPacket(bytes.data(), &info));
    REQUIRE(info.type_info != nullptr);
    CHECK(std::string(info.type_info->name) == name);
    CHECK(info.count == 4);  // header + initiator, address, value
  }
}

TEST_CASE("Indirect PM4 buffers cannot cross the end of physical memory",
          "[graphics][pm4]") {
  using rex::graphics::IsValidIndirectBufferRange;
  CHECK(IsValidIndirectBufferRange(0x1FFFFFFCu, 1));
  CHECK_FALSE(IsValidIndirectBufferRange(0x1FFFFFFCu, 2));
  CHECK_FALSE(IsValidIndirectBufferRange(0x20000000u, 1));
  CHECK_FALSE(IsValidIndirectBufferRange(0x1001, 1));
  CHECK_FALSE(IsValidIndirectBufferRange(0x1000, UINT32_MAX));
  CHECK(IsValidIndirectBufferRange(0x1000, 0));
}

TEST_CASE("CPU and CP synthesized registers use the same video values",
          "[graphics][pm4]") {
  using rex::graphics::ReadSpecialGpuRegister;
  unsigned video_queries = 0;
  auto video = [&] {
    ++video_queries;
    return std::make_pair(5120u, 1440u);
  };
  CHECK(ReadSpecialGpuRegister(0x0F00, video).value_or(0) == 0x08100748u);
  CHECK(ReadSpecialGpuRegister(0x0F01, video).value_or(0) == 0x0000200Eu);
  CHECK(ReadSpecialGpuRegister(0x0F2D, video).value_or(0) == 0x00BBBBBBu);
  CHECK(ReadSpecialGpuRegister(0x1951, video).value_or(0) == 1u);
  CHECK_FALSE(ReadSpecialGpuRegister(0x2000, video).has_value());
  CHECK_FALSE(ReadSpecialGpuRegister(0x10000, video).has_value());
  CHECK(video_queries == 0);
  CHECK(ReadSpecialGpuRegister(0x194C, video).value_or(0) == 1440u);
  CHECK(ReadSpecialGpuRegister(0x1961, video).value_or(0) == ((0x0FFFu << 16) | 1440u));
  CHECK(video_queries == 2);
}

TEST_CASE("PM4 register waits decode their full payload and compare masked values",
          "[graphics][pm4]") {
  using namespace rex::graphics;
  for (uint32_t opcode : {uint32_t(xenos::PM4_WAIT_REG_EQ), uint32_t(xenos::PM4_WAIT_REG_GTE)}) {
    // Include a trailing reserved word and a separate following packet.
    std::array<uint32_t, 7> words = {
        Type3(opcode, 5), 0xABCD0F2Du, 0xBBu, 0xFFu, 0xCAFE0100u, 0xDEADBEEFu, 0x80000000u};
    for (auto& word : words) {
      word = rex::byte_swap(word);
    }
    PacketInfo info{};
    REQUIRE(PacketDisassembler::DisasmPacket(
        reinterpret_cast<const uint8_t*>(words.data()), &info));
    CHECK(info.count == 6);
    CHECK(std::string(info.type_info->name) ==
          (opcode == xenos::PM4_WAIT_REG_EQ ? "PM4_WAIT_REG_EQ" : "PM4_WAIT_REG_GTE"));
    rex::memory::RingBuffer reader(reinterpret_cast<uint8_t*>(words.data()), sizeof(words));
    reader.set_write_offset(sizeof(words));
    reader.ReadAndSwap<uint32_t>();
    auto params = DecodePm4Wait(reader, opcode, 5);
    REQUIRE(params.has_value());
    CHECK_FALSE(params->is_memory);
    CHECK(params->address == 0x0F2Du);
    CHECK(params->interval == 0x100u);
    CHECK(params->Matches(0x0011BBu));
    CHECK_FALSE(params->Matches(0xAAu));
    CHECK(params->Matches(0xCCu) == (opcode == xenos::PM4_WAIT_REG_GTE));
    CHECK(reader.ReadAndSwap<uint32_t>() == 0x80000000u);
  }

  std::array<uint32_t, 6> words = {Type3(xenos::PM4_WAIT_REG_MEM, 5), 0x13u,
                                   0x1003u, 0x12u, 0xFFu, 0x200u};
  for (auto& word : words) {
    word = rex::byte_swap(word);
  }
  rex::memory::RingBuffer reader(reinterpret_cast<uint8_t*>(words.data()), sizeof(words));
  reader.set_write_offset(sizeof(words));
  reader.ReadAndSwap<uint32_t>();
  const auto offset = reader.read_offset();
  CHECK_FALSE(DecodePm4Wait(reader, xenos::PM4_WAIT_REG_MEM, 4));
  CHECK_FALSE(DecodePm4Wait(reader, xenos::PM4_WAIT_REG_EQ, 3));
  CHECK_FALSE(DecodePm4Wait(reader, xenos::PM4_WAIT_REG_GTE, 6));
  CHECK(reader.read_offset() == offset);
  auto params = DecodePm4Wait(reader, xenos::PM4_WAIT_REG_MEM, 5);
  REQUIRE(params.has_value());
  CHECK(params->is_memory);
  CHECK(params->address == 0x1003u);
  CHECK(params->interval == 0x200u);
  CHECK(params->Matches(0xFF12u));
  CHECK_FALSE(params->Matches(0x13u));
  CHECK(reader.read_count() == 0);
}

TEST_CASE("Skipping a PM4 payload preserves the following packet and rejects truncation",
          "[graphics][pm4]") {
  using rex::graphics::SkipPm4Payload;
  constexpr uint32_t kFollowing = Type3(rex::graphics::xenos::PM4_NOP, 1);
  std::array<uint32_t, 5> words = {Type3(0x7Fu, 2), 0x11111111u, 0x22222222u,
                                   kFollowing, 0x33333333u};
  for (auto& word : words) {
    word = rex::byte_swap(word);
  }
  rex::memory::RingBuffer reader(reinterpret_cast<uint8_t*>(words.data()), sizeof(words));
  reader.set_write_offset(sizeof(words));
  reader.ReadAndSwap<uint32_t>();
  const auto offset = reader.read_offset();
  CHECK_FALSE(SkipPm4Payload(reader, 5));
  CHECK(reader.read_offset() == offset);
  REQUIRE(SkipPm4Payload(reader, 2));
  CHECK(reader.ReadAndSwap<uint32_t>() == kFollowing);
  CHECK(reader.ReadAndSwap<uint32_t>() == 0x33333333u);
  CHECK(reader.read_count() == 0);
}
