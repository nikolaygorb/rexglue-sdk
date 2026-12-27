/**
 * @file        graphics/native_pass_pipelines_test.cpp
 * @brief       Native renderer: the list of its own passes' pipelines kept between runs
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/pass_pipelines.h>

using namespace rex::graphics::native;
using Kind = PassPipelineKind;
using Keys = std::vector<PassPipelineKey>;

TEST_CASE("Pass pipelines are read back as written", "[graphics][native_storage]") {
  const Keys keys = {{Kind::kEdramTransfer, 0xFEDCBA9876543210}, {Kind::kResolve, 37},
                     {Kind::kComposite, 1}};
  CHECK(ParsePassPipelines(SerializePassPipelines(keys)) == keys);
  CHECK(ParsePassPipelines(SerializePassPipelines({})) == Keys{});
}

TEST_CASE("Damaged pass pipeline files are not used", "[graphics][native_storage]") {
  const std::vector<uint8_t> good =
      SerializePassPipelines({{Kind::kEdramTransfer, 1}, {Kind::kResolve, 2}});
  CHECK_FALSE(ParsePassPipelines({}));
  // Any byte changed (the reserved word of the header isn't checked), or any
  // length.
  for (size_t i = 0; i < good.size(); ++i) {
    if (i >= 12 && i < 16) {
      continue;
    }
    std::vector<uint8_t> bad = good;
    bad[i] ^= 0x10;
    INFO("byte " << i);
    CHECK_FALSE(ParsePassPipelines(bad));
  }
  for (size_t size = 0; size < good.size(); ++size) {
    INFO("size " << size);
    CHECK_FALSE(ParsePassPipelines({good.begin(), good.begin() + size}));
  }
  std::vector<uint8_t> longer = good;
  longer.push_back(0);
  CHECK_FALSE(ParsePassPipelines(longer));
}

TEST_CASE("Pass pipelines of earlier runs are kept, up to a limit", "[graphics][native_storage]") {
  const Keys stored = {{Kind::kEdramTransfer, 5}, {Kind::kEdramTransfer, 7}};
  CHECK(MergePassPipelines({}, stored) == stored);
  CHECK(MergePassPipelines({{Kind::kResolve, 1}, {Kind::kEdramTransfer, 7},
                            {Kind::kEdramTransfer, 6}, {Kind::kResolve, 1}},
                           stored) == Keys{{Kind::kEdramTransfer, 5},
                                           {Kind::kEdramTransfer, 6},
                                           {Kind::kEdramTransfer, 7},
                                           {Kind::kResolve, 1}});

  Keys many;
  for (uint32_t i = 0; i < kMaxPassPipelines; ++i) {
    many.push_back({Kind::kEdramTransfer, i});
  }
  const Keys merged = MergePassPipelines({{Kind::kResolve, 9}}, many);
  CHECK(merged.size() == kMaxPassPipelines);
  // This run's isn't the one dropped.
  CHECK(merged.back() == PassPipelineKey{Kind::kResolve, 9});
  CHECK(ParsePassPipelines(SerializePassPipelines(merged)) == merged);
}

TEST_CASE("EDRAM transfer pipeline keys", "[graphics][native_storage]") {
  using Key = EdramTransferPipelineKey;
  // Every field apart from the others, as in the files.
  CHECK(Key{VkFormat(0xFFFFFFFF), 0, 0, 0, 0}.Pack() == 0xFFFFFFFFull);
  CHECK(Key{VK_FORMAT_UNDEFINED, 0xFF, 0, 0, 0}.Pack() == 0xFFull << 32);
  CHECK(Key{VK_FORMAT_UNDEFINED, 0, 3, 0, 0}.Pack() == 3ull << 40);
  CHECK(Key{VK_FORMAT_UNDEFINED, 0, 0, 4, 0}.Pack() == 4ull << 42);
  CHECK(Key{VK_FORMAT_UNDEFINED, 0, 0, 0, 0x7FFF}.Pack() == 0x7FFFull << 49);

  // Depth from colour, specialized at 2x (scale4 8).
  const Key key = {VK_FORMAT_D24_UNORM_S8_UINT, 1u << 2, Key::kMain, 1,
                   1 + ((8u << 8) | (1u << 4) | 6u)};
  const Key read = Key::Unpack(key.Pack());
  CHECK(read.Pack() == key.Pack());
  CHECK(read.dst_format == VK_FORMAT_D24_UNORM_S8_UINT);
  CHECK(read.dst_depth());
  CHECK_FALSE(read.src_depth());
  CHECK(read.scale4() == 8);
  // Made only at the scale it is for.
  CHECK(read.IsUsable(8));
  CHECK_FALSE(read.IsUsable(4));
  CHECK_FALSE(read.IsUsable(12));
  // At 1x, or not specialized: at any.
  CHECK(Key{VK_FORMAT_D24_UNORM_S8_UINT, 1u << 2, Key::kMain, 1, 1 + (4u << 8)}.IsUsable(8));
  CHECK(Key{VK_FORMAT_R8G8B8A8_UNORM, 0, Key::kMain, 1, 0}.IsUsable(12));
}

TEST_CASE("EDRAM transfer pipelines that can't exist are refused", "[graphics][native_storage]") {
  using Key = EdramTransferPipelineKey;
  constexpr VkFormat kColor = VK_FORMAT_R8G8B8A8_UNORM;
  constexpr VkFormat kDepth = VK_FORMAT_D32_SFLOAT_S8_UINT;
  constexpr uint32_t kDstMs = 1u << 0, kDstDepth = 1u << 2, kSrcDepth = 1u << 3,
                     kSampleShading = 1u << 4, kExport = 1u << 5, kSampleMask = 1u << 6,
                     kSameLayout = 1u << 7;
  // Ones the renderer makes.
  CHECK(Key{kColor, kDstMs | kSampleShading, Key::kMain, 4}.IsUsable(4));
  CHECK(Key{kColor, kSameLayout, Key::kMain, 1}.IsUsable(4));
  CHECK(Key{kDepth, kDstDepth, Key::kStencilBit, 1}.IsUsable(4));
  CHECK(Key{kDepth, kDstDepth | kDstMs | kSampleMask, Key::kStencilBit, 4}.IsUsable(4));
  CHECK(Key{kDepth, kDstDepth | kExport, Key::kDepthStencilExport, 1}.IsUsable(4));
  // The sample count and the shader disagree, or there is no such count.
  CHECK_FALSE(Key{kColor, kDstMs, Key::kMain, 1}.IsUsable(4));
  CHECK_FALSE(Key{kColor, 0, Key::kMain, 4}.IsUsable(4));
  CHECK_FALSE(Key{kColor, kDstMs, Key::kMain, 3}.IsUsable(4));
  CHECK_FALSE(Key{kColor, 0, Key::kMain, 0}.IsUsable(4));
  // Stencil into a colour target; the export without its shader, and back.
  CHECK_FALSE(Key{kColor, 0, Key::kStencilBit, 1}.IsUsable(4));
  CHECK_FALSE(Key{kDepth, kDstDepth, Key::kStencilExport, 1}.IsUsable(4));
  CHECK_FALSE(Key{kDepth, kDstDepth | kExport, Key::kMain, 1}.IsUsable(4));
  // Sample shading and the sample mask without samples, or together.
  CHECK_FALSE(Key{kColor, kSampleShading, Key::kMain, 1}.IsUsable(4));
  CHECK_FALSE(Key{kDepth, kDstDepth | kSampleMask, Key::kStencilBit, 1}.IsUsable(4));
  CHECK_FALSE(Key{kDepth, kDstDepth | kDstMs | kSampleMask | kSampleShading, Key::kStencilBit, 4}
                  .IsUsable(4));
  // The same-layout shader is for colour.
  CHECK_FALSE(Key{kColor, kSameLayout | kSrcDepth, Key::kMain, 1}.IsUsable(4));
}

TEST_CASE("Pass pipeline files are named by GPU", "[graphics][native_storage]") {
  CHECK(PassPipelinesFileName(0x4D5307E6, 0x10DE, 0x2704) == "4D5307E6.native.10de_2704.passes");
}
