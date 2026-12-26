#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>

#include "core/binary.hpp"
#include "core/math.hpp"
#include "game/phive.hpp"
#include "game/hss_native_material.hpp"

namespace gz::game {

// Independently verified in the 1.0.0 executable. The capsule constructor
// initializes caller-owned storage (no allocation). Its factory allocates
// 0xB0 for parameter 1 and writes the heap allocation size only afterward.
// Leave the constructor's non-owning size sentinel intact for stack use.
inline constexpr u32 kHssCapsuleCtor = 0x16e5140;
inline constexpr u32 kHssCapsuleVt = 0x482f5d0;
inline constexpr u32 kHssClosestVt = 0x4852750;
inline constexpr u32 kHssAllVt = 0x4855f08;
inline constexpr usize kHssAllCapacity = 16;
using HssHitBytes=std::array<u8,0xa0>;
// Native all-hit ABI: +0x20 array ptr, +0x28 size, +0x2c capacity.
// Native add copies a 0xa0 record, increases +0x28 and +0xc; unlike
// closest it never reduces the distance threshold. Use our own bounded
// add to prevent the native allocator from ever owning stack memory.
inline void hss_bounded_add(void* object, const void* hit) noexcept {
  auto* c=static_cast<u8*>(object);
  const i32 i=load_le<i32>(c+0x28);
  const auto data=load_le<uptr>(c+0x20);
  if (i<0 || i>=i32(kHssAllCapacity) || !data || data!=load_le<uptr>(c+0x38) ||
      load_le<u32>(c+0x2c)!=(0x80000000u|u32(kHssAllCapacity))) {
    store_le<u32>(c+0x30,1u);
    return;
  }
  std::memcpy(reinterpret_cast<void*>(data+usize(i)*0xa0),hit,0xa0);
  store_le<i32>(c+0x28,i+1);
  store_le<i32>(c+0xc,i+1);
}
inline constexpr u32 kHssWorldClosest = 0x1890668;
using HssCapsuleCtor = void(*)(void*, const Vec4*, const Vec4*, u32, f32) noexcept;
using HssWorldClosest = void(*)(uptr, const void*, const void*, void*) noexcept;

// Scheduling is separate from geometry and native collision selection.
enum class HssAimCadence : u8 { Steady, Moving, Fast };
constexpr u32 hss_aim_interval(HssAimCadence cadence) noexcept {
  switch(cadence) {
    case HssAimCadence::Moving: return 3;
    case HssAimCadence::Fast: return 1;
    default: return 6;
  }
}
constexpr bool hss_aim_sample_offsets(HssAimCadence cadence) noexcept {
  return cadence==HssAimCadence::Steady;
}

struct HssOverlapRequest {
  Vec3 center{};
  f32 radius = 0, length = 0;
  u32 frame = 0;
  bool verify_stored_point = false; // compare against the confirmed stored point, not an aim prediction
  f32 aim_uncertainty = 0; // metres, including allowed cached-centre drift; 0 for exact points
  HssAimCadence aim_cadence = HssAimCadence::Steady; // AIM only, never a geometry parameter
  f32 aim_lead=0; // one-frame extrapolation distance, metres (diagnostic/freshness only)
  bool valid() const noexcept {
    return center.bounded(99999.0f) && radius > 0.025f && radius < 0.20f &&
      length > 0.05f && length < 0.40f &&
      aim_uncertainty >= 0 && aim_uncertainty <= 0.10f;
  }
};

// Measured release-point error rises outside the well-sampled aim angles.
// Include the 1 cm permitted cached-centre drift. This is a heuristic
// confidence margin, not a mathematical bound on the animated bone pose.
inline constexpr f32 hss_ordered_aim_uncertainty(f32 sin_pitch) noexcept {
  const f32 magnitude=sin_pitch<0?-sin_pitch:sin_pitch;
  if (!(magnitude<=1.0f)) return 0.09f;
  const f32 blend=std::clamp((magnitude-0.65f)/0.25f,0.0f,1.0f);
  return 0.025f+0.065f*blend;
}

// Wrap-safe frame comparison. A confirmed point gets one immediate probe
// per world even if an aim probe ran in the preceding frame.
constexpr bool hss_overlap_due(const HssOverlapRequest& req, u32 frame, u32 last_aim,
                               u32 last_actual,u32 aim_interval=3u) noexcept {
  return frame-req.frame <= (req.verify_stored_point ? 20u : 2u) &&
    (req.verify_stored_point ? last_actual != req.frame : frame-last_aim >= aim_interval);
}

// Even one target body's shape traversal can place
// a hookable processed pair first while the private list ends with clank.
// Treat mixed materials as explicitly inconclusive; keep the real
// post-storage classifier independent.
enum class HssHitKind : u8 { Unresolved, Self, Other };
struct HssMaterialHit {
  HssHitKind kind = HssHitKind::Unresolved;
  u32 body = 0;
  std::optional<u32> flags{};
};
constexpr HssAimContact hss_classify_materials(std::span<const HssMaterialHit> hits,
                                                bool truncated) noexcept {
  if (truncated) return HssAimContact::Unknown;
  bool hookable=false, clank=false;
  for (const auto& h : hits) {
    if (h.kind==HssHitKind::Self) continue;
    if (h.kind!=HssHitKind::Other || !h.flags) return HssAimContact::Unknown;
    const bool can_hook=hss_native_material_hookable(*h.flags);
    hookable |= can_hook;
    clank |= !can_hook;
  }
  if (hookable && clank) return HssAimContact::Mixed;
  if (hookable) return HssAimContact::Hookable;
  if (clank) return HssAimContact::Clank;
  return HssAimContact::Miss;
}
// Enlarge the capsule only to check whether a nominal miss is close to
// a surface. Do not use the larger shape to predict a genuine contact.
inline constexpr f32 kHssMissGuardRadius=0.04f;
enum class HssMissGuard : u8 { NotRun, Clear, NearSurface, Unresolved };
constexpr HssAimContact hss_guard_miss(HssAimContact nominal,HssMissGuard guard,bool verify_stored_point) noexcept {
  if (verify_stored_point || nominal!=HssAimContact::Miss) return nominal;
  if (guard==HssMissGuard::Clear) return HssAimContact::Miss;
  if (guard==HssMissGuard::NearSurface) return HssAimContact::Near;
  return HssAimContact::Unknown;
}

struct HssOverlapResult {
  enum class Status : u32 { Incompatible, BadShape, BadCollector, Complete };
  Status status = Status::Incompatible;
  i32 count = 0;
  HssHitBytes hit{};
  std::array<HssHitBytes,kHssAllCapacity> all{};
  bool truncated=false;
};

// Mode 4 is built by the actual hookshot narrow-phase helper (0x39cdc80).
// Keep only identities from the genuine callback, never its stack query.
struct HssFilterBinding {
  uptr bullet=0, filter=0, codec=0, set=0;
  bool matches(const std::array<u8,0x38>& q, uptr live_bullet, uptr live_set) const noexcept {
    return bullet && bullet==live_bullet && set && set==live_set && filter && codec &&
      load_le<uptr>(q.data())==filter && load_le<uptr>(q.data()+8)==codec;
  }
};
inline HssFilterBinding hss_capture_filter(const std::array<u8,0x38>& q,
    uptr bullet, uptr set, uptr narrow_bullet) noexcept {
  if (!bullet || !set || bullet!=narrow_bullet ||
      load_le<uptr>(q.data()+0x18)!=bullet ||
      load_le<u32>(q.data()+0x10)!=0xffffu ||
      load_le<u32>(q.data()+0x14)!=4u ||
      load_le<u32>(q.data()+0x20)!=0x00fb0001u ||
      !load_le<uptr>(q.data()) || !load_le<uptr>(q.data()+8))
    return {};
  return {bullet,load_le<uptr>(q.data()),load_le<uptr>(q.data()+8),set};
}

// Only run on the native query's own synchronized thread and while the
// original request's collision filter/material codec/user-data are alive.
// Mode 4 supplies experimental native contact prediction; mode 1 remains
// supported for host tests and comparison.
inline HssOverlapResult hss_run_private_overlap(
    HssCapsuleCtor construct, HssWorldClosest closest, uptr world,
    uptr capsule_vt, uptr collector_vt,
    const std::array<u8, 0x38>& live_query, const HssOverlapRequest& req,
    f32 margin = 0.0f, uptr hook_filter_context = 0, uptr all_vt = 0) noexcept {
  HssOverlapResult result{};
  const auto* q = live_query.data();
  // Exact observed closest-points request family; do not run on point/ray
  // query routes, null filter contexts or other filter modes.
  if (!construct || !closest || !world || !capsule_vt || !collector_vt ||
      (!req.valid() || !(margin >= 0.0f && margin <= 0.05f)) || !load_le<uptr>(q) || !load_le<uptr>(q+8) ||
      load_le<u32>(q+0x10) != 0xffffu || load_le<u32>(q+0x14) != 1u ||
      !load_le<uptr>(q+0x18) || load_le<u32>(q+0x20) != 0x00fb0001u ||
      !load_le<uptr>(q+0x28) || load_le<f32>(q+0x30) != 0.0f)
    return result;

  alignas(32) std::array<u8, 0xb0 + 0x20> shape{};
  alignas(16) const Vec4 a{0,0,req.length,0}, b{0,0,0,0};
  for (usize i=0xb0;i<shape.size();++i) shape[i]=0xa5;
  construct(shape.data(), &a, &b, 1u, req.radius);
  const auto shape_ok = [&]() noexcept {
    if (load_le<uptr>(shape.data()) != capsule_vt ||
        load_le<u64>(shape.data()+8) != 0xffffffffull ||
        load_le<u64>(shape.data()+0x10) != 1u ||
        load_le<u32>(shape.data()+0x18) != 0x00410102u ||
        load_le<uptr>(shape.data()+0x20) || load_le<uptr>(shape.data()+0x28) ||
        load_le<uptr>(shape.data()+0x30) ||
        load_le<u32>(shape.data()+0x38) != 0x48u ||
        load_le<u32>(shape.data()+0x3c) != 2u ||
        load_le<u64>(shape.data()+0x40) || load_le<u64>(shape.data()+0x48) ||
        load_le<u64>(shape.data()+0x50) || load_le<u64>(shape.data()+0x58) ||
        load_le<u64>(shape.data()+0x60) ||
        load_le<f32>(shape.data()+0x68) != req.radius ||
        load_le<u64>(shape.data()+0x70) != 0x30u ||
        load_le<f32>(shape.data()+0x80) != 0.0f ||
        load_le<f32>(shape.data()+0x84) != 0.0f ||
        load_le<f32>(shape.data()+0x88) != req.length ||
        load_le<f32>(shape.data()+0x8c) != 0.0f ||
        load_le<f32>(shape.data()+0x90) != 0.0f ||
        load_le<f32>(shape.data()+0x94) != 0.0f ||
        load_le<uptr>(shape.data()+0xa0) || load_le<uptr>(shape.data()+0xa8))
      return false;
    for (usize i=0xb0;i<shape.size();++i) if (shape[i]!=0xa5) return false;
    return true;
  };
  if (!shape_ok()) { result.status=HssOverlapResult::Status::BadShape; return result; }

  // Private native closest-hit collector, exact initialization seen in
  // native wrapper (0x48FF68..0x48FFAC). Reset method stores the same
  // sentinel, count=0. Its add/reserve methods only access inline +0x20
  // record, so no allocator, ownership, or destructor call is required.
  alignas(32) std::array<u8, 0xc0 + 0x20> collector{};
  store_le<uptr>(collector.data(),collector_vt);
  store_le<u64>(collector.data()+0x10,0x43effffe00000000ull);
  store_le<u64>(collector.data()+0x68,0xffffu);
  store_le<u64>(collector.data()+0x90,0xffffu);
  // Private vtable preserves native reset/get-data/reserve(false) ABI.
  // The two metadata words preceding the vtable are copied as well.
  alignas(16) std::array<uptr,10> custom_vt{};
  alignas(32) std::array<HssHitBytes,kHssAllCapacity+1> records{};
  uptr expected_vt=collector_vt;
  if (all_vt) {
    if (!hook_filter_context) return result;
    std::memcpy(custom_vt.data(),reinterpret_cast<const void*>(all_vt-16),sizeof(custom_vt));
    custom_vt[8]=reinterpret_cast<uptr>(&hss_bounded_add); // vtable+0x30
    expected_vt=reinterpret_cast<uptr>(custom_vt.data()+2);
    store_le<uptr>(collector.data(),expected_vt);
    store_le<uptr>(collector.data()+0x20,reinterpret_cast<uptr>(records.data()));
    store_le<u32>(collector.data()+0x28,0u);
    store_le<u32>(collector.data()+0x2c,0x80000000u|u32(kHssAllCapacity));
    store_le<u32>(collector.data()+0x30,0u);
    store_le<uptr>(collector.data()+0x38,reinterpret_cast<uptr>(records.data()));
    records.back().fill(0xa5);
  }
  for (usize i=0xc0;i<collector.size();++i) collector[i]=0xa5;
  // Clone the synchronous const query. Only borrow its live filter/context
  // for the duration of this call. Never write or retain those pointers.
  alignas(32) std::array<u8, 0x40> query{};
  std::memcpy(query.data(),q,live_query.size());
  store_le<uptr>(query.data()+0x28,reinterpret_cast<uptr>(shape.data()));
  store_le<f32>(query.data()+0x30,margin);
  if (hook_filter_context) {
    store_le<u32>(query.data()+0x14,4u);
    store_le<uptr>(query.data()+0x18,hook_filter_context);
  }
  // Native hkPreciseTransform is 0x50 bytes: identity rotation,
  // float translation at +0x30, trailing precision offsets zero.
  alignas(32) const std::array<f32,20> transform{
    1,0,0,0, 0,1,0,0, 0,0,1,0, req.center.x,req.center.y,req.center.z,1, 0,0,0,0
  };
  closest(world,query.data(),transform.data(),collector.data());
  if (!shape_ok()) { result.status=HssOverlapResult::Status::BadShape; return result; }
  bool guard=true;
  for (usize i=0xc0;i<collector.size();++i) guard &= collector[i]==0xa5;
  const i32 count=load_le<i32>(collector.data()+0xc);
  if (all_vt) {
    for (u8 v:records.back()) guard &= v==0xa5;
    if (!guard || load_le<uptr>(collector.data())!=expected_vt ||
        load_le<uptr>(collector.data()+0x20)!=reinterpret_cast<uptr>(records.data()) ||
        load_le<uptr>(collector.data()+0x38)!=reinterpret_cast<uptr>(records.data()) ||
        load_le<u32>(collector.data()+0x2c)!=(0x80000000u|u32(kHssAllCapacity)) ||
        count<0 || count>i32(kHssAllCapacity) ||
        count!=load_le<i32>(collector.data()+0x28) ||
        load_le<u32>(collector.data()+0x30)>1u) {
      result.status=HssOverlapResult::Status::BadCollector; return result;
    }
    for (i32 i=0;i<count;++i) {
      const auto distance=load_le<f64>(records[i].data()+0x28);
      if (!(distance>-100.0 && distance<100.0)) {
        result.status=HssOverlapResult::Status::BadCollector; return result;
      }
      result.all[i]=records[i];
    }
    result.count=count;
    result.truncated=load_le<u32>(collector.data()+0x30)!=0;
    result.status=HssOverlapResult::Status::Complete;
    return result;
  }
  if (!guard || load_le<uptr>(collector.data())!=collector_vt || !(count==0 || count==1)) {
    result.status=HssOverlapResult::Status::BadCollector; return result;
  }
  if (count) {
    const auto distance=load_le<f64>(collector.data()+0x20+0x28);
    if (!(distance > -100.0 && distance < 100.0)) {
      result.status=HssOverlapResult::Status::BadCollector; return result;
    }
    std::memcpy(result.hit.data(),collector.data()+0x20,result.hit.size());
  }
  result.count=count;
  result.status=HssOverlapResult::Status::Complete;
  return result;
}
} // namespace gz::game
