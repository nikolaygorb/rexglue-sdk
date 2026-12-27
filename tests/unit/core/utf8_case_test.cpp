/**
 * @file        core/utf8_case_test.cpp
 * @brief       Tests for the ASCII case conversion helpers of rex::string
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/string/utf8.h>

TEST_CASE("utf8_lower_ascii lowers ASCII letters only", "[utf8]") {
  CHECK(rex::string::utf8_lower_ascii("Hello, World 123") == "hello, world 123");
  CHECK(rex::string::utf8_lower_ascii("\xC3\x86" "BLE \xC3\x85" "B") ==
        "\xC3\x86" "ble \xC3\x85" "b");
}

TEST_CASE("utf8_upper_ascii raises ASCII letters only", "[utf8]") {
  CHECK(rex::string::utf8_upper_ascii("Hello, World 123") == "HELLO, WORLD 123");
  CHECK(rex::string::utf8_upper_ascii("HELLO") == "HELLO");
  CHECK(rex::string::utf8_upper_ascii("\xC3\xA6" "ble \xC3\xA5" "b") ==
        "\xC3\xA6" "BLE \xC3\xA5" "B");
}

TEST_CASE("utf8_ends_with_case matches a suffix in any case", "[utf8]") {
  CHECK(rex::string::utf8_ends_with_case("xenonjklatin.xttp", ".xttp"));
  CHECK(rex::string::utf8_ends_with_case("aac.xexp", ".XEXP"));
  CHECK(rex::string::utf8_ends_with_case("foo", "foo"));
  CHECK(rex::string::utf8_ends_with_case("foo", ""));
  CHECK_FALSE(rex::string::utf8_ends_with_case("foo.xttp", ".xex"));
  CHECK_FALSE(rex::string::utf8_ends_with_case("foo", "o.foo"));
  CHECK_FALSE(rex::string::utf8_ends_with_case("", "foo"));
}

TEST_CASE("Guest ANSI names preserve UTF-8 and decode Windows-1252", "[utf8]") {
  using rex::string::guest_ansi_to_utf8;
  CHECK(guest_ansi_to_utf8("Caf\xE9") == "Caf\xC3\xA9");
  CHECK(guest_ansi_to_utf8("Caf\xC3\xA9") == "Caf\xC3\xA9");
  CHECK(guest_ansi_to_utf8("\x80\x96") == "\xE2\x82\xAC\xE2\x80\x93");
  CHECK(rex::string::utf8_is_valid(guest_ansi_to_utf8("\x81\xFF")));
  CHECK(guest_ansi_to_utf8("").empty());
}
