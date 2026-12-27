/**
 * @file        tests/unit/kernel/ob_name_test.cpp
 * @brief       Tests for the \??\ and \System??\ name helpers of xboxkrnl
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <string>

#include <rex/kernel/xboxkrnl/ob.h>
#include <rex/system/kernel_state.h>

using rex::kernel::xboxkrnl::xeObStripDosDevicesPrefix;
using rex::kernel::xboxkrnl::xeObSymbolicLinkName;

TEST_CASE("Only exact kernel object type addresses select the built-in allocator", "[kernel][ob]") {
  using rex::kernel::xboxkrnl::IsBuiltinObjectType;
  using rex::system::KernelGuestGlobals;
  constexpr uint32_t base = 0x40000000;
  constexpr uint32_t first = base + offsetof(KernelGuestGlobals, ExThreadObjectType);
  constexpr uint32_t last = base + offsetof(KernelGuestGlobals, ObSymbolicLinkObjectType);
  CHECK(IsBuiltinObjectType(base, first));
  CHECK(IsBuiltinObjectType(base, last));
  CHECK(IsBuiltinObjectType(base, base + offsetof(KernelGuestGlobals, ExEventObjectType)));
  CHECK_FALSE(IsBuiltinObjectType(base, first + 4));
  CHECK_FALSE(IsBuiltinObjectType(base, first - 1));
  CHECK_FALSE(IsBuiltinObjectType(base, last + sizeof(rex::system::X_OBJECT_TYPE)));
  CHECK_FALSE(IsBuiltinObjectType(0, first));
}

TEST_CASE("Guest symbolic link paths decode legacy ANSI bytes", "[kernel][ob]") {
  CHECK(xeObSymbolicLinkName("\\??\\Caf\xE9:") == xeObSymbolicLinkName("\\??\\Caf\xC3\xA9:"));
}

TEST_CASE("xeObStripDosDevicesPrefix drops a leading DOS devices directory", "[kernel][ob]") {
  std::string path = "\\??\\game:\\file.bin";
  xeObStripDosDevicesPrefix(path);
  REQUIRE(path == "game:\\file.bin");

  std::string plain = "game:\\file.bin";
  xeObStripDosDevicesPrefix(plain);
  REQUIRE(plain == "game:\\file.bin");

  // Only a leading prefix.
  std::string inner = "game:\\??\\file.bin";
  xeObStripDosDevicesPrefix(inner);
  REQUIRE(inner == "game:\\??\\file.bin");

  // \System??\ in any case (xenia-edge d4c0f95a2).
  for (const char* prefix : {"\\System??\\", "\\system??\\", "\\SYSTEM??\\"}) {
    std::string system = std::string(prefix) + "game:\\file.bin";
    xeObStripDosDevicesPrefix(system);
    REQUIRE(system == "game:\\file.bin");
  }
  std::string short_name = "\\System??";
  xeObStripDosDevicesPrefix(short_name);
  REQUIRE(short_name == "\\System??");
  std::string one_mark = "\\System?\\game:";
  xeObStripDosDevicesPrefix(one_mark);
  REQUIRE(one_mark == "\\System?\\game:");
  // Bytes after the prefix are kept as they are.
  std::string bytes = "\\System??\\\xFF\xFE";
  xeObStripDosDevicesPrefix(bytes);
  REQUIRE(bytes == "\xFF\xFE");
}

TEST_CASE("xeObSymbolicLinkName gives one name for every spelling", "[kernel][ob]") {
  REQUIRE(xeObSymbolicLinkName("\\??\\D:") == "D:");
  REQUIRE(xeObSymbolicLinkName("\\System??\\D:") == "D:");
  REQUIRE(xeObSymbolicLinkName("\\system??\\UPDATE:") == "UPDATE:");
  REQUIRE(xeObSymbolicLinkName("GAME:") == "GAME:");
  REQUIRE(xeObSymbolicLinkName("\\??\\D:\\") == xeObSymbolicLinkName("D:"));
}
