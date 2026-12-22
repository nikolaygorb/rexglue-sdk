/**
 * @brief Native clear rectangle coverage and precise occlusion contributions.
 * @license BSD 3-Clause License; see LICENSE in the project root.
 */
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <rex/graphics/native/scale.h>

namespace rex::graphics::native {

// The rectangle-list vertex epilogue synthesizes a fourth position as
// position_1 - position_0 + position_2, after the viewport NDC transform.
// Equal finite depths with W = 1 guarantee that the extrapolated depth is
// identical too, independent of vertex order. Merely clamping the three
// original vertices to the same endpoint is insufficient.
inline bool ClearRectangleDepthIsUniform(std::span<const float, 3> depths) {
  return std::isfinite(depths[0]) && depths[0] == depths[1] && depths[0] == depths[2];
}

// Prove that a rectangle list's three vertices, or the two triangles of a
// strip/list, cover an axis-aligned rectangle exactly. The caller has
// already transformed every vertex to integral guest pixel edges.
inline bool GetClearQuadRect(std::span<const std::array<int32_t, 2>> vertices,
                             Rect& rect) {
  if (vertices.size() != 3 && vertices.size() != 4 && vertices.size() != 6) {
    return false;
  }
  Rect bounds{vertices[0][0], vertices[0][1], vertices[0][0], vertices[0][1]};
  for (const auto& vertex : vertices) {
    bounds.left = std::min(bounds.left, vertex[0]);
    bounds.top = std::min(bounds.top, vertex[1]);
    bounds.right = std::max(bounds.right, vertex[0]);
    bounds.bottom = std::max(bounds.bottom, vertex[1]);
  }
  if (bounds.empty()) {
    return false;
  }
  uint32_t corners[6];
  for (size_t i = 0; i < vertices.size(); ++i) {
    const auto& vertex = vertices[i];
    if ((vertex[0] != bounds.left && vertex[0] != bounds.right) ||
        (vertex[1] != bounds.top && vertex[1] != bounds.bottom)) {
      return false;
    }
    corners[i] = uint32_t(vertex[0] == bounds.right) |
                 (uint32_t(vertex[1] == bounds.bottom) << 1);
  }
  const uint32_t a = (1u << corners[0]) | (1u << corners[1]) | (1u << corners[2]);
  // The host rectangle-list vertex epilogue reconstructs its fourth corner.
  if (vertices.size() == 3) {
    if (std::popcount(a) != 3) {
      return false;
    }
    rect = bounds;
    return true;
  }
  const size_t second = vertices.size() == 4 ? 1 : 3;
  const uint32_t b = (1u << corners[second]) | (1u << corners[second + 1]) |
                     (1u << corners[second + 2]);
  // The shared edge must be a diagonal (opposite corners), so the triangles
  // neither overlap nor leave half the rectangle uncovered.
  const uint32_t shared = a & b;
  if (std::popcount(a) != 3 || std::popcount(b) != 3 ||
      (shared != 0b1001 && shared != 0b0110)) {
    return false;
  }
  rect = bounds;
  return true;
}

// A query's count for a fully covered rectangle with every sample passing.
// Only an integral contribution may be separated from another query segment
// without changing its rounded guest sample count at a fractional scale.
inline std::optional<uint64_t> ExactClearGuestSamples(const Rect& rect, uint32_t scale4,
                                                     uint32_t samples) {
  if (rect.empty() || scale4 < kScale4Min || scale4 > kScale4Max || !samples) {
    return std::nullopt;
  }
  const Rect host = ScaleRect(rect, scale4);
  const uint64_t host_samples =
      uint64_t(host.right - host.left) * (host.bottom - host.top) * samples;
  const uint32_t area16 = scale4 * scale4;
  if ((host_samples * 16) % area16) {
    return std::nullopt;
  }
  return host_samples * 16 / area16;
}

}  // namespace rex::graphics::native
