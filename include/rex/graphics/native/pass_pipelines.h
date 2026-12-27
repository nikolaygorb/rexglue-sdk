/**
 * @file        graphics/native/pass_pipelines.h
 * @brief       Native renderer: the pipelines of its own passes, remembered between runs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <rex/graphics/native/scale.h>
#include <rex/hash.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::native {

// The renderer's own passes (EDRAM transfers, converting resolves, composites)
// make their pipelines on the command processor thread at the first use, in
// the middle of a frame. Which ones a title used is kept in a file for each
// GPU, and they are made at the next start. A key is the pass's own.
enum class PassPipelineKind : uint32_t {
  kEdramTransfer = 1,
  kResolve = 2,
  kComposite = 3,
};

struct PassPipelineKey {
  PassPipelineKind kind = PassPipelineKind::kEdramTransfer;
  uint64_t key = 0;
  auto operator<=>(const PassPipelineKey&) const = default;
};

// More than any title was seen to use many times over; a longer file is
// damaged.
constexpr uint32_t kMaxPassPipelines = 1024;
// Changed with the meaning of any pass's key.
constexpr uint32_t kPassPipelinesVersion = 0x20261226;

inline std::string PassPipelinesFileName(uint32_t title_id, uint32_t vendor_id,
                                         uint32_t device_id) {
  return fmt::format("{:08X}.native.{:04x}_{:04x}.passes", title_id, vendor_id, device_id);
}

namespace pass_pipelines_internal {
struct Header {
  uint32_t magic;
  uint32_t version;
  uint32_t count;
  uint32_t reserved;
  uint64_t records_hash;
};
struct Record {
  uint32_t kind;
  uint32_t reserved;
  uint64_t key;
};
static_assert(sizeof(Header) == 24 && sizeof(Record) == 16);
// 'NVPP'.
constexpr uint32_t kMagic = 0x5050564E;
}  // namespace pass_pipelines_internal

inline std::vector<uint8_t> SerializePassPipelines(const std::vector<PassPipelineKey>& keys) {
  using namespace pass_pipelines_internal;
  std::vector<Record> records;
  records.reserve(keys.size());
  for (const PassPipelineKey& key : keys) {
    records.push_back({uint32_t(key.kind), 0, key.key});
  }
  const size_t records_size = records.size() * sizeof(Record);
  const Header header = {kMagic, kPassPipelinesVersion, uint32_t(records.size()), 0,
                         XXH3_64bits(records.data(), records_size)};
  std::vector<uint8_t> data(sizeof(header) + records_size);
  std::memcpy(data.data(), &header, sizeof(header));
  if (records_size) {
    std::memcpy(data.data() + sizeof(header), records.data(), records_size);
  }
  return data;
}

// Nothing for another version's or a damaged file.
inline std::optional<std::vector<PassPipelineKey>> ParsePassPipelines(
    const std::vector<uint8_t>& data) {
  using namespace pass_pipelines_internal;
  Header header;
  if (data.size() < sizeof(header)) {
    return std::nullopt;
  }
  std::memcpy(&header, data.data(), sizeof(header));
  if (header.magic != kMagic || header.version != kPassPipelinesVersion ||
      header.count > kMaxPassPipelines ||
      data.size() != sizeof(header) + size_t(header.count) * sizeof(Record) ||
      XXH3_64bits(data.data() + sizeof(header), data.size() - sizeof(header)) !=
          header.records_hash) {
    return std::nullopt;
  }
  std::vector<PassPipelineKey> keys;
  keys.reserve(header.count);
  for (uint32_t i = 0; i < header.count; ++i) {
    Record record;
    std::memcpy(&record, data.data() + sizeof(header) + size_t(i) * sizeof(record),
                sizeof(record));
    keys.push_back({PassPipelineKind(record.kind), record.key});
  }
  return keys;
}

// `used` (this run's) with what `stored` has besides (made under other
// settings), sorted, no longer than the file may be; this run's go first.
inline std::vector<PassPipelineKey> MergePassPipelines(std::vector<PassPipelineKey> used,
                                                       const std::vector<PassPipelineKey>& stored) {
  std::sort(used.begin(), used.end());
  used.erase(std::unique(used.begin(), used.end()), used.end());
  const size_t used_count = used.size();
  for (const PassPipelineKey& key : stored) {
    if (!std::binary_search(used.begin(), used.begin() + used_count, key)) {
      used.push_back(key);
    }
  }
  if (used.size() > kMaxPassPipelines) {
    used.resize(kMaxPassPipelines);
  }
  std::sort(used.begin(), used.end());
  used.erase(std::unique(used.begin(), used.end()), used.end());
  return used;
}

// The key of an EDRAM transfer pipeline: everything it is made from.
struct EdramTransferPipelineKey {
  // EdramTransfers::PassKind.
  static constexpr uint32_t kMain = 0, kStencilBit = 1, kDepthStencilExport = 2,
                            kStencilExport = 3;

  VkFormat dst_format = VK_FORMAT_UNDEFINED;
  // Of the pixel shader: EdramTransfers::GetPixelShader.
  uint32_t variant = 0;
  uint32_t kind = kMain;
  uint32_t dst_samples = 1;
  // 1 + the specialization word (formats in bits 0-7, scale4 in 8-12, the MSAA
  // alias bit 13), or 0 when not specialized.
  uint32_t specialization = 0;

  bool dst_multisampled() const { return variant & 1; }
  bool src_multisampled() const { return (variant >> 1) & 1; }
  bool dst_depth() const { return (variant >> 2) & 1; }
  bool src_depth() const { return (variant >> 3) & 1; }
  bool sample_shading() const { return (variant >> 4) & 1; }
  bool stencil_export() const { return (variant >> 5) & 1; }
  bool stencil_sample_mask() const { return (variant >> 6) & 1; }
  bool same_layout() const { return (variant >> 7) & 1; }
  uint32_t scale4() const { return ((specialization - 1) >> 8) & 31; }

  uint64_t Pack() const {
    return uint64_t(uint32_t(dst_format)) | (uint64_t(variant) << 32) | (uint64_t(kind) << 40) |
           (uint64_t(dst_samples) << 42) | (uint64_t(specialization) << 49);
  }
  static EdramTransferPipelineKey Unpack(uint64_t key) {
    EdramTransferPipelineKey out;
    out.dst_format = VkFormat(uint32_t(key));
    out.variant = uint32_t(key >> 32) & 0xFF;
    out.kind = uint32_t(key >> 40) & 3;
    out.dst_samples = uint32_t(key >> 42) & 0x7F;
    out.specialization = uint32_t(key >> 49);
    return out;
  }

  // Whether the renderer could have made it, for one read from a file, and
  // draws at `current_scale4` or 1x could use it now.
  bool IsUsable(uint32_t current_scale4) const {
    const bool samples_valid = dst_samples == 1 || dst_samples == 2 || dst_samples == 4;
    if (!samples_valid || dst_multisampled() != (dst_samples != 1) ||
        stencil_export() != (kind == kDepthStencilExport || kind == kStencilExport) ||
        (kind != kMain && !dst_depth()) || (sample_shading() && dst_samples == 1) ||
        (stencil_sample_mask() &&
         (kind != kStencilBit || dst_samples == 1 || sample_shading())) ||
        (same_layout() && (src_depth() || dst_depth()))) {
      return false;
    }
    return !specialization || scale4() == kScale4Min || scale4() == current_scale4;
  }
};

}  // namespace rex::graphics::native
