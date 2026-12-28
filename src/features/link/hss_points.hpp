#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>

#include "core/binary.hpp"
#include "core/containers.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "game/env.hpp"

namespace gz::features {

inline constexpr i32 kHssStepMin = -10;
inline constexpr i32 kHssStepMax = 3;
inline constexpr usize kHssPointNameMax = 31;
inline constexpr usize kHssPointsMax = 32;

struct HssPoint {
  Vec3 pos{};
  FixedString<kHssPointNameMax + 1> name{};
};
using HssPoints = FixedVec<HssPoint, kHssPointsMax>;

constexpr f64 hss_editor_step(i32 exponent) noexcept {
  constexpr std::array<f64, 14> steps = {
      1e-10, 1e-9, 1e-8, 1e-7, 1e-6, 1e-5, 1e-4, 1e-3, 1e-2, 1e-1, 1, 10, 100, 1000};
  return steps[static_cast<usize>(std::clamp(exponent, kHssStepMin, kHssStepMax) - kHssStepMin)];
}

enum class HssPushDirection : u8 { Forward, Backward, Left, Right };

inline std::optional<Vec3> hss_editor_push(Vec3 pos, f64 x, f64 z, f64 step,
                                          HssPushDirection direction) noexcept {
  const f32 length = fast_sqrtf(static_cast<f32>(x * x + z * z));
  if (!(length > 1e-6f && length < 10.0f))
    return std::nullopt;
  // Across Link's facing uses the same right = forward x up basis as the camera.
  f64 dx = x;
  f64 dz = z;
  switch (direction) {
    case HssPushDirection::Forward: break;
    case HssPushDirection::Backward: dx = -x; dz = -z; break;
    case HssPushDirection::Left: dx = z; dz = -x; break;
    case HssPushDirection::Right: dx = -z; dz = x; break;
  }
  const f64 scale = step / length;
  pos.x = static_cast<f32>(pos.x + dx * scale);
  pos.z = static_cast<f32>(pos.z + dz * scale);
  return pos.bounded(game::kMaxWorldCoord) ? std::optional{pos} : std::nullopt;
}

inline bool hss_point_name_valid(std::string_view name) noexcept {
  if (name.empty() || name.size() > kHssPointNameMax)
    return false;
  for (const unsigned char c : name)
    if (c < 32 || c == 127)
      return false;
  return true;
}

// HSS1, count, then X/Y/Z IEEE float32 values and a zero-padded UTF-8 name.
inline constexpr u32 kHssPointsMagic = 0x31535348u;
inline constexpr usize kHssPointsHeader = 8;
inline constexpr usize kHssPointBytes = 12 + kHssPointNameMax + 1;
using HssPointsFile = std::array<u8, kHssPointsHeader + kHssPointBytes * kHssPointsMax>;

inline usize encode_hss_points(const HssPoints& points, HssPointsFile& file) noexcept {
  store_le(file.data(), kHssPointsMagic);
  store_le(file.data() + 4, static_cast<u32>(points.size()));
  usize offset = kHssPointsHeader;
  for (const auto& point : points) {
    u8* const row = file.data() + offset;
    store_le(row, point.pos.x);
    store_le(row + 4, point.pos.y);
    store_le(row + 8, point.pos.z);
    std::memset(row + 12, 0, kHssPointNameMax + 1);
    std::memcpy(row + 12, point.name.view().data(), point.name.view().size());
    offset += kHssPointBytes;
  }
  return offset;
}

inline bool decode_hss_points(std::span<const u8> file, HssPoints& points) noexcept {
  if (file.size() < kHssPointsHeader || load_le<u32>(file.data()) != kHssPointsMagic)
    return false;
  const u32 count = load_le<u32>(file.data() + 4);
  if (count > kHssPointsMax || file.size() != kHssPointsHeader + count * kHssPointBytes)
    return false;
  HssPoints decoded{};
  for (usize i = 0; i < count; ++i) {
    const u8* const row = file.data() + kHssPointsHeader + i * kHssPointBytes;
    HssPoint point{.pos = {load_le<f32>(row), load_le<f32>(row + 4), load_le<f32>(row + 8)}};
    const auto name = cstr_view(reinterpret_cast<const char*>(row + 12), kHssPointNameMax + 1);
    if (!point.pos.bounded(game::kMaxWorldCoord) || !hss_point_name_valid(name))
      return false;
    point.name.assign(name);
    (void)decoded.push_back(point);
  }
  points = decoded;
  return true;
}

}  // namespace gz::features
