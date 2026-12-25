#pragma once

#include <algorithm>
#include <array>
#include <optional>

#include "core/math.hpp"
#include "game/hss_native_overlap.hpp"

namespace gz::game {

// World +0x410 (1.0.0 implementation main+0x1890C6C) enumerates
// the body IDs used by the real bullet narrow phase, BEFORE any
// hit-order rotation. world +0x118 resolves those IDs afterward.
// These are offline-verified entry points, not enabled runtime calls.
inline constexpr u32 kHssWorldBodyQuery = 0x1890c6c;
inline constexpr u32 kHssWorldBodyResolve = 0x1796108;

struct HssBroadphaseBounds {
  Vec4 min{}, max{};
};

// Stationary identity-rotation capsule branch of main+0x37FF520.
// The wrapper expands by max(scaled radius, Phive configured minimum),
// then adds the translation. The default minimum is 0.05 only when the
// manager/config pointer is null. Supply the actual verified minimum;
// never infer it from the raw narrow-phase records or widen the shape.
inline std::optional<HssBroadphaseBounds> hss_stationary_broadphase_bounds(
    const HssOverlapRequest& req, f32 configured_minimum) noexcept {
  if (!req.valid() || !(configured_minimum >= 0.0f && configured_minimum <= 1.0f))
    return std::nullopt;
  const f32 radius=std::max(req.radius,configured_minimum);
  const auto c=req.center;
  // Keep the local-offset-then-translation order of the native AABB
  // calculation rather than adding the length to world z first.
  return HssBroadphaseBounds{
    {(-radius)+c.x,(-radius)+c.y,(-radius)+c.z,0.0f},
    {radius+c.x,radius+c.y,(req.length+radius)+c.z,0.0f}
  };
}

// The stationary dispatcher at 0x39CD850 uses the 0x50-byte AABB query
// header at SP+0x80 with min/max vectors at +0x30/+0x40. Build private
// bytes from validated filter identities. This is intentionally a pure
// constructor: execution is separate from the output-array allocator
// and native target-list lifetime.
inline std::optional<std::array<u8,0x50>> hss_make_stationary_body_query(
    const HssFilterBinding& binding, const std::array<u8,0x38>& live,
    uptr bullet, uptr set, const HssOverlapRequest& req,
    f32 configured_minimum) noexcept {
  if (!binding.matches(live,bullet,set) ||
      load_le<u32>(live.data()+0x10)!=0xffffu ||
      load_le<u32>(live.data()+0x14)!=1u ||
      load_le<u32>(live.data()+0x20)!=0x00fb0001u)
    return std::nullopt;
  const auto bounds=hss_stationary_broadphase_bounds(req,configured_minimum);
  if (!bounds) return std::nullopt;
  std::array<u8,0x50> query{};
  store_le<uptr>(query.data(),binding.filter);
  store_le<uptr>(query.data()+8,binding.codec);
  store_le<u32>(query.data()+0x10,0xffffu);
  store_le<u32>(query.data()+0x14,4u);
  store_le<uptr>(query.data()+0x18,bullet);
  store_le<u32>(query.data()+0x20,0x00fb0001u);
  std::memcpy(query.data()+0x30,&bounds->min,sizeof(Vec4));
  std::memcpy(query.data()+0x40,&bounds->max,sizeof(Vec4));
  return query;
}

}  // namespace gz::game
