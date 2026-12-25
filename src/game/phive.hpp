#pragma once

#include <array>
#include <optional>

#include "core/math.hpp"
#include "core/binary.hpp"
#include "core/types.hpp"

namespace gz::game {

struct CctHandles {
  uptr actor = 0;
  uptr property = 0;
  uptr body = 0;
};

struct RaycastHit {
  Vec3 pos{};
  Vec3 normal{};
};

// Direct low-level setter on a resolved CctHandles.
bool cct_force_no_hit(const CctHandles& cct, bool enable) noexcept;

// Moves Link's controller to `position` (each axis within +-100000) and, when `rotation` (a 3x3
// row-major matrix) is given, turns it; then stops his vertical velocity.
bool cct_teleport(Vec3 position, const f32* rotation) noexcept;

// Temporary collision bypass for Link (re-resolves controller every call; fails closed).
bool cct_noclip_begin() noexcept;
bool cct_noclip_move(Vec3 position) noexcept;
void cct_noclip_end() noexcept;
bool cct_noclip_active() noexcept;

// Safe controller operations (with collision enabled).
std::optional<Vec3> cct_velocity(uptr expected_actor) noexcept;
bool cct_set_velocity(uptr expected_actor, Vec3 vel) noexcept;
bool cct_set_vertical_velocity(uptr expected_actor, f32 y) noexcept;
bool cct_reset_vertical_velocity(uptr expected_actor) noexcept;
std::optional<Vec3> cct_body_velocity(uptr body) noexcept;
bool cct_body_add_vertical_velocity(uptr body, f32 dy, Vec3* before = nullptr) noexcept;
std::optional<bool> cct_on_ground(uptr expected_actor) noexcept;
bool cct_clear_fall_distance(uptr expected_actor) noexcept;

// Link's live Havok motion record (hknpMotion + 0x10: position doubles + 48-byte motion state).
uptr cct_motion_record() noexcept;

// Havok world traversal helpers (world_idx: 0 = entities, 1 = sensors).
uptr phive_world_ptr(u32 world_idx) noexcept;
uptr phive_hknp_body_at(uptr world, u32 body_idx) noexcept;
uptr phive_hknp_motion_at(uptr world, u32 motion_id) noexcept;

// Shared terrain / LOS raycast service (used by voidmap, guardview, placer).
bool phive_raycast_ready() noexcept;
std::optional<RaycastHit> phive_ground_cast(Vec3 from, Vec3 to) noexcept;
// Native capsule-overlap outcome and its confidence variants.
enum class HssAimContact : u8 { Unknown, Miss, Clank, Hookable, Mixed, Near, NearHookable, NearClank, SampledMiss, SampledClank, SampledHookable };
constexpr const char* hss_aim_contact_name(HssAimContact c) noexcept {
  switch (c) {
    case HssAimContact::Miss: return "miss";
    case HssAimContact::Clank: return "clank";
    case HssAimContact::Hookable: return "success";
    case HssAimContact::Mixed: return "mixed";
    case HssAimContact::Near: return "near";
    case HssAimContact::NearHookable: return "near_success";
    case HssAimContact::NearClank: return "near_clank";
    case HssAimContact::SampledMiss: return "sampled_miss";
    case HssAimContact::SampledClank: return "sampled_clank";
    case HssAimContact::SampledHookable: return "sampled_success";
    default: return "unknown";
  }
}
// Verified typical native dimensions, used for geometry diagnostics.
// The live predictor and viewer require the actual decoded native shape.
inline constexpr f32 kHssCapsuleRadius = 0.075f;
inline constexpr f32 kHssCapsuleLength = 0.20f;
struct HssCapsuleGeometry {
  f32 radius = kHssCapsuleRadius;
  f32 length = kHssCapsuleLength;
};
struct HssNativeCapsule {
  Vec3 a{}, b{};
  f32 radius = 0;
  // Only use dimensions live when the native axis and origin agree with
  // the independently calibrated world-space contact geometry.
  std::optional<HssCapsuleGeometry> aligned_geometry() const noexcept {
    const Vec3 rear = a.z <= b.z ? a : b, front = a.z <= b.z ? b : a;
    if (!rear.bounded(0.001f) || !(front.x > -0.001f && front.x < 0.001f &&
        front.y > -0.001f && front.y < 0.001f) ||
        !(front.z > 0.05f && front.z < 0.40f)) return std::nullopt;
    return HssCapsuleGeometry{radius, front.z - rear.z};
  }
};
// hknpConvexShape (Havok 2025.2): per-field relative offset + count,
// packed 12-byte vertices and convex radius. Restrict reads to the
// verified 0xB0 allocation, never follow a relative offset outside it.
inline std::optional<HssNativeCapsule> decode_hss_native_capsule(std::span<const u8> bytes) noexcept {
  if (bytes.size() != 0xb0 || load_le<u32>(bytes.data()+8) != 0xb0 ||
      load_le<u32>(bytes.data()+0x3c) != 2 || load_le<u32>(bytes.data()+0x4c) != 0)
    return std::nullopt;
  const i32 rel = load_le<i32>(bytes.data()+0x38);
  if (rel < 0 || rel > 0xb0 - 0x38 - 24 || (rel & 3)) return std::nullopt;
  const usize at = 0x38 + static_cast<usize>(rel);
  if (at < 0x78) return std::nullopt;
  HssNativeCapsule c{load_le<Vec3>(bytes.data()+at), load_le<Vec3>(bytes.data()+at+12),
                     load_le<f32>(bytes.data()+0x68)};
  if (!c.a.bounded(1.0f) || !c.b.bounded(1.0f) ||
      !(c.radius > 0.025f && c.radius < 0.20f) ||
      !(dist_sq(c.a,c.b) > 0.05f*0.05f && dist_sq(c.a,c.b) < 0.40f*0.40f))
    return std::nullopt;
  return c;
}
// For a unit contact normal pointing toward the capsule, this is the
// inferred support in the direction opposite the normal.
constexpr f32 hss_capsule_support(Vec3 normal, HssCapsuleGeometry g = {}) noexcept {
  return g.radius + g.length * (normal.z < 0.0f ? -normal.z : 0.0f);
}
}  // namespace gz::game
