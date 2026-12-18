#include <array>
#include <bit>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/system/format.h>
#include <rex/system/xmemory.h>

#include "test_memory.h"

namespace rex::kernel::xam {
std::optional<std::string> FormatRtlDebugPrint(PPCContext& ctx, memory::Memory& memory);
}

namespace {
struct Args {
  std::vector<uint64_t> values;
  size_t index = 0;
  uint32_t get32() { return static_cast<uint32_t>(values.at(index++)); }
  uint64_t get64() { return values.at(index++); }
};
std::string Format(const char* pattern, std::initializer_list<uint64_t> values,
                   uint8_t* base = nullptr) {
  rex::system::format::StringFormatData data(reinterpret_cast<const uint8_t*>(pattern));
  Args args{values};
  CHECK(rex::system::format::format_core(base, data, args, false) >= 0);
  return data.str();
}
}  // namespace

TEST_CASE("The guest formatter handles full-width integers and bounded precision",
          "[kernel][format]") {
  CHECK(Format("%I64u", {UINT64_MAX}) == "18446744073709551615");
  CHECK(Format("%I64d", {0x8000000000000000ull}) == "-9223372036854775808");
  CHECK(Format("%I64x", {UINT64_MAX}) == "ffffffffffffffff");
  CHECK(Format("%llu", {0x1234567800000009ull}) == "9");
  CHECK(Format("%.512d", {1}).size() == 512);
  CHECK(Format("%#.512o", {1}).size() == 512);
  CHECK(Format("%.999999f", {std::bit_cast<uint64_t>(1.0)}).size() == 514);
  CHECK(Format("ab%Qcd", {}) == "abQcd");
}

TEST_CASE("Counted printf strings use their byte length without a terminator", "[kernel][format]") {
  alignas(16) std::array<uint8_t, 128> memory{};
  auto* length = reinterpret_cast<rex::be<uint16_t>*>(memory.data() + 16);
  auto* pointer = reinterpret_cast<rex::be<uint32_t>*>(memory.data() + 20);
  *length = 3;
  *pointer = 32;
  std::memcpy(memory.data() + 32, "abcd", 4);
  CHECK(Format("[%5Z]", {16}, memory.data()) == "[  abc]");
  CHECK(Format("%Z", {0}, memory.data()) == "(null)");
  *length = 4;
  auto* wide = reinterpret_cast<rex::be<uint16_t>*>(memory.data() + 32);
  wide[0] = 'A';
  wide[1] = 'B';
  CHECK(Format("%wZ", {16}, memory.data()) == "AB");
}

TEST_CASE("RtlDebugPrint bounds guest reads and formats register and stack arguments",
          "[kernel][format][debug_print]") {
  using namespace rex::memory;
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = memory.LookupHeapByType(false, 4096);
  uint32_t address = 0;
  REQUIRE(heap->Alloc(4096, 4096, kMemoryAllocationReserve | kMemoryAllocationCommit,
                      kMemoryProtectRead | kMemoryProtectWrite, false, &address));
  auto* buffer = memory.TranslateVirtual<char*>(address);
  std::memcpy(buffer, "GFX", 4);
  PPCContext ctx{};
  ctx.r3.u32 = 1;
  ctx.r4.u32 = address;
  ctx.r5.u32 = address + 32;
  ctx.r1.u32 = address + 512;
  ctx.r6.u32 = 1;
  ctx.r7.u32 = 2;
  ctx.r8.u32 = 3;
  ctx.r9.u32 = 4;
  ctx.r10.u32 = 5;
  *memory.TranslateVirtual<rex::be<uint64_t>*>(ctx.r1.u32 + 0x50) = 6;
  auto format = [&](const char* pattern) {
    std::strcpy(buffer + 32, pattern);
    return rex::kernel::xam::FormatRtlDebugPrint(ctx, memory);
  };
  CHECK(format("%u %u %u %u %u %u") == "ERR[GFX]: 1 2 3 4 5 6");
  CHECK(format("%1024u") == "ERR[GFX]: " + std::string(259, ' '));
  ctx.r6.u32 = address;
  CHECK(format("%s") == "ERR[GFX]: GFX");
  ctx.r6.u32 = UINT32_MAX;
  CHECK_FALSE(format("%s").has_value());
  ctx.r1.u32 = UINT32_MAX;
  CHECK_FALSE(format("%u %u %u %u %u %u").has_value());
  ctx.r6.u32 = address + 256;
  CHECK(format("a%nb") == "ERR[GFX]: ab");
  CHECK(uint32_t(*memory.TranslateVirtual<rex::be<uint32_t>*>(address + 256)) == 1);
  ctx.r5.u32 = UINT32_MAX;
  CHECK_FALSE(format("ignored").has_value());
  ctx.r3.u32 = 3;
  ctx.r5.u32 = address + 32;
  CHECK_FALSE(format("ignored").has_value());
  CHECK(heap->Release(address, nullptr));
}

TEST_CASE("RtlDebugPrint checks strings once per guest page they cross",
          "[kernel][format][debug_print]") {
  using namespace rex::memory;
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = memory.LookupHeapByType(false, 4096);
  uint32_t address = 0;
  REQUIRE(heap->Alloc(8192, 4096, kMemoryAllocationReserve | kMemoryAllocationCommit,
                      kMemoryProtectRead | kMemoryProtectWrite, false, &address));
  auto* buffer = memory.TranslateVirtual<char*>(address);
  std::memcpy(buffer, "%s", 3);
  std::memcpy(buffer + 4094, "AB", 2);
  std::memcpy(buffer + 4096, "CD", 3);
  PPCContext ctx{};
  ctx.r3.u32 = 2;
  ctx.r5.u32 = address;
  ctx.r1.u32 = address + 512;
  ctx.r6.u32 = address + 4094;
  CHECK(rex::kernel::xam::FormatRtlDebugPrint(ctx, memory) == "WRN[(null)]: ABCD");
  CHECK(rex::system::format::IsGuestElementReadable(memory, address, 2, 2047));
  CHECK(rex::system::format::IsGuestElementReadable(memory, address + 1, 2, 2047));

  // The string runs into a page without committed memory.
  REQUIRE(heap->Decommit(address + 4096, 4096));
  CHECK_FALSE(rex::kernel::xam::FormatRtlDebugPrint(ctx, memory).has_value());
  CHECK_FALSE(rex::system::format::IsGuestElementReadable(memory, address + 1, 2, 2047));
  CHECK_FALSE(rex::system::format::IsGuestElementReadable(memory, UINT32_MAX, 2, 0));
  CHECK(heap->Release(address, nullptr));
}
