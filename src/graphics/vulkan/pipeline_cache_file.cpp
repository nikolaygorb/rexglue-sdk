/**
 * @file        graphics/vulkan/pipeline_cache_file.cpp
 * @brief       The driver's VkPipelineCache kept in a file between runs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/vulkan/pipeline_cache_file.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <system_error>

#include <rex/filesystem.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/device.h>

namespace rex::graphics::vulkan {

namespace {

// 'RXPC'.
constexpr uint32_t kTrailerMagic = 0x43505852;

struct Trailer {
  uint32_t magic;
  uint32_t code_version;
  uint64_t data_size;
  uint64_t base_size;
};
static_assert(sizeof(Trailer) == 24);

bool WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& data,
               const Trailer* trailer) {
  std::filesystem::path temporary_path = path;
  temporary_path += ".tmp";
  FILE* file = rex::filesystem::OpenFile(temporary_path, "wb");
  if (!file) {
    return false;
  }
  bool written = fwrite(data.data(), 1, data.size(), file) == data.size();
  if (trailer) {
    written = written && fwrite(trailer, sizeof(*trailer), 1, file) == 1;
  }
  written &= fclose(file) == 0;
  std::error_code error_code;
  if (written) {
    std::filesystem::rename(temporary_path, path, error_code);
  }
  if (!written || error_code) {
    std::filesystem::remove(temporary_path, error_code);
    return false;
  }
  return true;
}

}  // namespace

PipelineCacheFileStamp PipelineCacheFileStamp::Of(const std::vector<uint8_t>& data) {
  PipelineCacheFileStamp stamp;
  stamp.size = data.size();
  stamp.hash = XXH3_64bits(data.data(), data.size());
  stamp.valid = true;
  return stamp;
}

bool PipelineCacheFileStamp::Matches(const std::vector<uint8_t>& data) const {
  return valid && size == data.size() && Matches(Of(data));
}

std::vector<uint8_t> ReadPipelineCacheFile(const std::filesystem::path& path) {
  std::vector<uint8_t> data;
  FILE* file = rex::filesystem::OpenFile(path, "rb");
  if (!file) {
    return data;
  }
  rex::filesystem::Seek(file, 0, SEEK_END);
  const int64_t size = rex::filesystem::Tell(file);
  if (size > 0) {
    data.resize(size_t(size));
    rex::filesystem::Seek(file, 0, SEEK_SET);
    if (fread(data.data(), 1, data.size(), file) != data.size()) {
      data.clear();
    }
  }
  fclose(file);
  return data;
}

bool WritePipelineCacheFile(const std::filesystem::path& path, const std::vector<uint8_t>& data) {
  return WriteFile(path, data, nullptr);
}

std::vector<uint8_t> ReadTaggedPipelineCacheFile(const std::filesystem::path& path,
                                                 PipelineCacheFileTag& tag_out) {
  tag_out = {};
  std::vector<uint8_t> data = ReadPipelineCacheFile(path);
  Trailer trailer;
  if (data.size() < sizeof(trailer)) {
    return {};
  }
  const size_t data_size = data.size() - sizeof(trailer);
  std::memcpy(&trailer, data.data() + data_size, sizeof(trailer));
  if (trailer.magic != kTrailerMagic || trailer.data_size != data_size) {
    return {};
  }
  data.resize(data_size);
  tag_out.code_version = trailer.code_version;
  tag_out.base_size = trailer.base_size;
  return data;
}

bool WriteTaggedPipelineCacheFile(const std::filesystem::path& path,
                                  const std::vector<uint8_t>& data,
                                  const PipelineCacheFileTag& tag) {
  const Trailer trailer = {kTrailerMagic, tag.code_version, data.size(), tag.base_size};
  return WriteFile(path, data, &trailer);
}

bool IsPipelineCacheOversized(uint64_t size, uint64_t base_size, uint64_t limit) {
  return limit && size > limit && size / 2 >= base_size;
}

const char* PipelineCacheHeaderMismatch(const std::vector<uint8_t>& data, uint32_t vendor_id,
                                        uint32_t device_id, const uint8_t* pipeline_cache_uuid) {
  VkPipelineCacheHeaderVersionOne header;
  static_assert(sizeof(header) == 16 + VK_UUID_SIZE);
  if (data.size() < sizeof(header)) {
    return "shorter than its header";
  }
  // Written least significant byte first whatever the host's order: as the
  // little-endian hosts read it.
  std::memcpy(&header, data.data(), sizeof(header));
  if (header.headerSize < sizeof(header) || header.headerSize > data.size()) {
    return "its header is damaged";
  }
  if (header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE) {
    return "another header version";
  }
  if (header.vendorID != vendor_id || header.deviceID != device_id) {
    return "made on another GPU";
  }
  if (std::memcmp(header.pipelineCacheUUID, pipeline_cache_uuid, VK_UUID_SIZE) != 0) {
    return "made by another driver version";
  }
  return nullptr;
}

const char* PipelineCacheHeaderMismatch(const std::vector<uint8_t>& data,
                                        const ui::vulkan::VulkanDevice& device) {
  VkPhysicalDeviceProperties properties = {};
  device.vulkan_instance()->functions().vkGetPhysicalDeviceProperties(device.physical_device(),
                                                                      &properties);
  return PipelineCacheHeaderMismatch(data, properties.vendorID, properties.deviceID,
                                     properties.pipelineCacheUUID);
}

bool GetPipelineCacheData(const ui::vulkan::VulkanDevice& device, VkPipelineCache cache,
                          size_t max_size, std::vector<uint8_t>& data_out,
                          size_t* cache_size_out) {
  data_out.clear();
  if (cache_size_out) {
    *cache_size_out = 0;
  }
  if (cache == VK_NULL_HANDLE) {
    return false;
  }
  const ui::vulkan::VulkanDevice::Functions& dfn = device.functions();
  const VkDevice vk_device = device.device();
  // A few tries: each sizes the buffer from a fresh query.
  for (uint32_t attempt = 0; attempt < 4; ++attempt) {
    size_t size = 0;
    if (dfn.vkGetPipelineCacheData(vk_device, cache, &size, nullptr) != VK_SUCCESS) {
      break;
    }
    if (cache_size_out) {
      *cache_size_out = size;
    }
    if (size > max_size) {
      break;
    }
    if (!size) {
      return true;
    }
    // Room for pipelines the workers create meanwhile, within the limit.
    size_t capacity = std::min(size + size / 8 + 65536, std::max(size, max_size));
    data_out.resize(capacity);
    const VkResult result = dfn.vkGetPipelineCacheData(vk_device, cache, &capacity,
                                                       data_out.data());
    if (result == VK_SUCCESS) {
      data_out.resize(capacity);
      if (cache_size_out) {
        *cache_size_out = capacity;
      }
      return true;
    }
    // VK_INCOMPLETE: it grew past the room; anything else is a failure.
    if (result != VK_INCOMPLETE) {
      break;
    }
  }
  data_out.clear();
  return false;
}

}  // namespace rex::graphics::vulkan
