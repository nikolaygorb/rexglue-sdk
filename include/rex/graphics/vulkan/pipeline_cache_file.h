/**
 * @file        graphics/vulkan/pipeline_cache_file.h
 * @brief       The driver's VkPipelineCache kept in a file between runs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::ui::vulkan {
class VulkanDevice;
}  // namespace rex::ui::vulkan

namespace rex::graphics::vulkan {

// The bytes of a cache file as loaded or last written, to tell whether a new
// snapshot of the driver's cache differs. The driver's cache only grows, and
// one created from a file usually serializes back to the same bytes while
// nothing new was compiled: such a snapshot isn't written again.
struct PipelineCacheFileStamp {
  size_t size = 0;
  uint64_t hash = 0;
  bool valid = false;

  static PipelineCacheFileStamp Of(const std::vector<uint8_t>& data);
  bool Matches(const std::vector<uint8_t>& data) const;
  // Two stamps of bytes, valid both (a stamp of nothing never matches).
  bool Matches(const PipelineCacheFileStamp& other) const {
    return valid && other.valid && size == other.size && hash == other.hash;
  }
};

// The whole file; empty when it is missing or can't be read.
std::vector<uint8_t> ReadPipelineCacheFile(const std::filesystem::path& path);

// Through a temporary file renamed over the old one, so an exit or a failure
// while writing leaves the previous file.
bool WritePipelineCacheFile(const std::filesystem::path& path, const std::vector<uint8_t>& data);

// What a cache file holds besides the driver's data, in a trailer after it (the
// driver's data has no place for it).
struct PipelineCacheFileTag {
  // The version of the generated code the pipelines were made from. A
  // VkPipelineCache never forgets, so one of older code would only grow.
  uint32_t code_version = 0;
  // The size of the data after the session that started it empty; 0: unknown.
  uint64_t base_size = 0;
};

// The driver's data without the trailer, and the trailer. Empty when the file
// is missing or has no whole trailer.
std::vector<uint8_t> ReadTaggedPipelineCacheFile(const std::filesystem::path& path,
                                                 PipelineCacheFileTag& tag_out);
// As WritePipelineCacheFile.
bool WriteTaggedPipelineCacheFile(const std::filesystem::path& path,
                                  const std::vector<uint8_t>& data,
                                  const PipelineCacheFileTag& tag);

// Whether a cache should be started again empty: over the limit (0: none), and
// at least twice what it was when last started empty, so that a title that
// needs more than the limit isn't compiled from nothing at every start.
bool IsPipelineCacheOversized(uint64_t size, uint64_t base_size, uint64_t limit);

// Why this data can't initialize a cache on the device with these identifiers
// (from its VkPipelineCacheHeaderVersionOne), nullptr when it can. A driver
// ignores a foreign cache by itself, and some crashed on one instead, so the
// data is dropped before it reaches the driver and the reason is logged.
const char* PipelineCacheHeaderMismatch(const std::vector<uint8_t>& data, uint32_t vendor_id,
                                        uint32_t device_id, const uint8_t* pipeline_cache_uuid);
const char* PipelineCacheHeaderMismatch(const std::vector<uint8_t>& data,
                                        const ui::vulkan::VulkanDevice& device);

// vkGetPipelineCacheData into data_out, with room for pipelines created
// between the size query and the copy (VK_INCOMPLETE is retried). The cache
// is internally synchronized, so this may run on any thread while pipelines
// are created with it. False when the data couldn't be taken whole, or when
// the cache is larger than max_size (its size is in *cache_size_out either
// way, when given).
bool GetPipelineCacheData(const ui::vulkan::VulkanDevice& device, VkPipelineCache cache,
                          size_t max_size, std::vector<uint8_t>& data_out,
                          size_t* cache_size_out = nullptr);

}  // namespace rex::graphics::vulkan
