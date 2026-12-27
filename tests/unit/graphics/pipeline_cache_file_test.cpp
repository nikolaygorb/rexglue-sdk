/**
 * @file        graphics/pipeline_cache_file_test.cpp
 * @brief       Tests for the driver's pipeline cache file (header check, stamp, atomic write)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <vector>

#include <rex/graphics/vulkan/pipeline_cache_file.h>

namespace {

using namespace rex::graphics::vulkan;
namespace fs = std::filesystem;

constexpr uint32_t kVendor = 0x10DE;
constexpr uint32_t kDevice = 0x2704;
constexpr uint8_t kUuid[VK_UUID_SIZE] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

// A header as vkGetPipelineCacheData writes it, then driver data.
std::vector<uint8_t> MakeCache(uint32_t vendor = kVendor, uint32_t device = kDevice,
                               const uint8_t* uuid = kUuid, size_t payload = 64) {
  VkPipelineCacheHeaderVersionOne header = {};
  header.headerSize = sizeof(header);
  header.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
  header.vendorID = vendor;
  header.deviceID = device;
  std::memcpy(header.pipelineCacheUUID, uuid, VK_UUID_SIZE);
  std::vector<uint8_t> data(sizeof(header) + payload, 0xA5);
  std::memcpy(data.data(), &header, sizeof(header));
  return data;
}

struct Scratch {
  fs::path root;
  explicit Scratch(const char* name)
      : root(fs::temp_directory_path() / "rexglue_pipeline_cache_file_test" / name) {
    fs::remove_all(root);
    fs::create_directories(root);
  }
  ~Scratch() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

}  // namespace

TEST_CASE("Pipeline cache header of this device and driver is accepted",
          "[graphics][pipeline_cache_file]") {
  CHECK(PipelineCacheHeaderMismatch(MakeCache(), kVendor, kDevice, kUuid) == nullptr);
}

TEST_CASE("Pipeline cache header of another GPU, driver or format is refused",
          "[graphics][pipeline_cache_file]") {
  uint8_t other_uuid[VK_UUID_SIZE];
  std::memcpy(other_uuid, kUuid, VK_UUID_SIZE);
  other_uuid[15] ^= 1;
  CHECK(PipelineCacheHeaderMismatch(MakeCache(0x1002), kVendor, kDevice, kUuid) != nullptr);
  CHECK(PipelineCacheHeaderMismatch(MakeCache(kVendor, 0x2705), kVendor, kDevice, kUuid) !=
        nullptr);
  CHECK(PipelineCacheHeaderMismatch(MakeCache(kVendor, kDevice, other_uuid), kVendor, kDevice,
                                    kUuid) != nullptr);

  std::vector<uint8_t> short_data = MakeCache();
  short_data.resize(sizeof(VkPipelineCacheHeaderVersionOne) - 1);
  CHECK(PipelineCacheHeaderMismatch(short_data, kVendor, kDevice, kUuid) != nullptr);
  CHECK(PipelineCacheHeaderMismatch({}, kVendor, kDevice, kUuid) != nullptr);

  std::vector<uint8_t> bad_version = MakeCache();
  const uint32_t version = 7;
  std::memcpy(bad_version.data() + 4, &version, sizeof(version));
  CHECK(PipelineCacheHeaderMismatch(bad_version, kVendor, kDevice, kUuid) != nullptr);

  // headerSize past the end of the data.
  std::vector<uint8_t> bad_size = MakeCache(kVendor, kDevice, kUuid, 0);
  const uint32_t header_size = uint32_t(bad_size.size() + 1);
  std::memcpy(bad_size.data(), &header_size, sizeof(header_size));
  CHECK(PipelineCacheHeaderMismatch(bad_size, kVendor, kDevice, kUuid) != nullptr);
}

TEST_CASE("Pipeline cache stamp matches the same bytes only", "[graphics][pipeline_cache_file]") {
  const std::vector<uint8_t> data = MakeCache();
  const PipelineCacheFileStamp stamp = PipelineCacheFileStamp::Of(data);
  CHECK(stamp.Matches(data));

  std::vector<uint8_t> changed = data;
  changed.back() ^= 1;
  CHECK_FALSE(stamp.Matches(changed));  // Same size, other bytes.
  std::vector<uint8_t> grown = data;
  grown.push_back(0);
  CHECK_FALSE(stamp.Matches(grown));

  // Nothing loaded or written yet: every snapshot is new.
  CHECK_FALSE(PipelineCacheFileStamp{}.Matches(data));
  CHECK_FALSE(PipelineCacheFileStamp{}.Matches(std::vector<uint8_t>{}));
  CHECK_FALSE(PipelineCacheFileStamp{}.Matches(PipelineCacheFileStamp{}));
  CHECK(stamp.Matches(PipelineCacheFileStamp::Of(data)));
}

TEST_CASE("Pipeline cache file is written whole and replaces the old one",
          "[graphics][pipeline_cache_file]") {
  Scratch scratch("write");
  const fs::path path = scratch.root / "4D5307E6.native.vk.bin";
  CHECK(ReadPipelineCacheFile(path).empty());

  const std::vector<uint8_t> first = MakeCache(kVendor, kDevice, kUuid, 128);
  REQUIRE(WritePipelineCacheFile(path, first));
  CHECK(ReadPipelineCacheFile(path) == first);

  const std::vector<uint8_t> second = MakeCache(kVendor, kDevice, kUuid, 16);
  REQUIRE(WritePipelineCacheFile(path, second));
  CHECK(ReadPipelineCacheFile(path) == second);
  CHECK_FALSE(fs::exists(scratch.root / "4D5307E6.native.vk.bin.tmp"));
}

TEST_CASE("Pipeline cache file write failure keeps the old file",
          "[graphics][pipeline_cache_file]") {
  Scratch scratch("write_failure");
  // The destination is a directory: the rename fails, the temporary goes.
  const fs::path path = scratch.root / "cache.bin";
  fs::create_directories(path / "inside");
  CHECK_FALSE(WritePipelineCacheFile(path, MakeCache()));
  CHECK(fs::is_directory(path));
  CHECK_FALSE(fs::exists(scratch.root / "cache.bin.tmp"));
}

TEST_CASE("Tagged pipeline cache file gives the driver's data back without the trailer",
          "[graphics][pipeline_cache_file]") {
  Scratch scratch("tagged");
  const fs::path path = scratch.root / "cache.bin";
  const std::vector<uint8_t> data = MakeCache();
  REQUIRE(WriteTaggedPipelineCacheFile(path, data, {0x20261228, 1234}));
  PipelineCacheFileTag tag;
  CHECK(ReadTaggedPipelineCacheFile(path, tag) == data);
  CHECK(tag.code_version == 0x20261228);
  CHECK(tag.base_size == 1234);

  // Without a trailer (written before there was one), or cut off: not used.
  REQUIRE(WritePipelineCacheFile(path, data));
  CHECK(ReadTaggedPipelineCacheFile(path, tag).empty());
  CHECK(tag.code_version == 0);
  REQUIRE(WriteTaggedPipelineCacheFile(path, data, {1, 2}));
  fs::resize_file(path, fs::file_size(path) - 1);
  CHECK(ReadTaggedPipelineCacheFile(path, tag).empty());
  CHECK(ReadTaggedPipelineCacheFile(scratch.root / "missing.bin", tag).empty());
}

TEST_CASE("Pipeline cache starts again when it has outgrown its use",
          "[graphics][pipeline_cache_file]") {
  CHECK_FALSE(IsPipelineCacheOversized(100, 50, 256));
  CHECK(IsPipelineCacheOversized(300, 100, 256));
  CHECK(IsPipelineCacheOversized(300, 0, 256));
  // A title that needs more than the limit isn't compiled anew at every start.
  CHECK_FALSE(IsPipelineCacheOversized(300, 290, 256));
  CHECK(IsPipelineCacheOversized(600, 290, 256));
  // No limit.
  CHECK_FALSE(IsPipelineCacheOversized(1ull << 40, 0, 0));
}
