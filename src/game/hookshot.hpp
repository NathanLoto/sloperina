#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "core/math.hpp"
#include "core/types.hpp"

namespace gz::game {

struct GameEnv;

inline constexpr u32 kLongshotKey = 0xAD28A0F2u;
inline constexpr u32 kHookshotKey = 0x9472DF51u;
inline constexpr usize kHookshotStates = 6;
inline constexpr usize kHookshotRecordSize = 0xF8;
inline constexpr usize kHookshotBoneMax = 64;
inline constexpr usize kHookshotRefNameMax = 96;
inline constexpr u32 kHookshotSnapshotVersion = 2u;

struct HookshotWeaponInfo {
  u32 key;
  const char* name;
};

inline constexpr std::array<HookshotWeaponInfo, 2> kHookshotWeapons{{
    {kLongshotKey, "longshot"},
    {kHookshotKey, "hookshot"},
}};

namespace hsoff {
inline constexpr u32 kRecStart = 0xA0;   // Vec3: where the shot started (Link's hand)
inline constexpr u32 kRecTarget = 0xAC;  // Vec3: the aimed spot
inline constexpr u32 kRecActive = 0xD8;
inline constexpr u32 kRecState = 0xDE;
inline constexpr u32 kRecReady = 0xE0;
}  // namespace hsoff

enum class HookshotRefKind : u8 {
  Empty = 0,
  Link = 1,
  Hook = 2,
  Banc = 3,
  Session = 4,
};

struct HookshotActorRef {
  u64 instance_id = 0;
  u32 runtime_id = 0;
  u16 flags = 0;
  HookshotRefKind kind = HookshotRefKind::Empty;
  std::array<char, kHookshotRefNameMax> name{};
};

struct HookshotStateData {
  u32 vtable = 0;
  std::array<u8, kHookshotRecordSize> data{};
};

// Mirrors ShootableComponent+0x20..0x2B.
struct HookshotComponentFlags {
  u32 mode = 0;
  u32 current_state = 0;
  u32 flag = 0;
};
static_assert(sizeof(HookshotComponentFlags) == 0x0C);

// Mirrors one 18-float pose block in the native Bullet controller (+0x4C current, +0x94 previous).
struct HookshotBulletPose {
  Vec3 pos{};
  std::array<f32, 9> rot{};
  Vec3 vel{};
  Vec3 ang_vel{};
};
static_assert(sizeof(HookshotBulletPose) == 18 * sizeof(f32));

struct HookshotBulletMotion {
  HookshotBulletPose curr{};
  HookshotBulletPose prev{};
};
static_assert(sizeof(HookshotBulletMotion) == 36 * sizeof(f32));

struct HookshotComponentSnapshot {
  u32 vtable = 0;
  HookshotComponentFlags flags{};
  std::array<u8, 4> tail{};  // +0x260..0x263
  Vec3 pos{};
  std::array<f32, 9> rot{};
  std::array<HookshotStateData, kHookshotStates> states{};

  std::array<u8, kHookshotRecordSize> cached_record{};
  std::array<char, kHookshotBoneMax> cached_bone{};
  HookshotActorRef cached_hook{};
  HookshotActorRef cached_attachment{};
  std::array<u8, 24> vectors_a{};  // +0x100..0x117
  std::array<u8, 24> vectors_b{};  // +0x12C..0x143
  std::array<u8, 64> motion{};     // +0x264..0x2A3
};

struct HookshotQuerySnapshot {
  u32 empty_vtable = 0;
  Vec3 origin{};
  Vec3 direction{};
};

struct HookshotBulletSnapshot {
  u32 vtable = 0;
  u32 body_vtable = 0;
  u32 mode = 0;
  bool enabled = false;
  bool body_suppressed = false;
  HookshotBulletMotion motion{};
};

// Self-contained, all-zero default-constructible snapshot of one Shootable_Hook weapon record.
// Memfiles store its bytes as they are: a layout change needs a new kHookshotSnapshotVersion.
struct HookshotRecordSnapshot {
  u32 version = 0;
  u32 key = 0;
  std::array<u8, 0x14> bucket{};  // weapon bucket +0x24..0x37
  std::array<u8, kHookshotRecordSize> record{};
  std::array<char, kHookshotBoneMax> bone{};
  bool tracked_storage = false;
  bool have_hook = false;

  HookshotActorRef attachment{};
  HookshotActorRef hit{};

  HookshotComponentSnapshot component{};
  HookshotQuerySnapshot query{};
  HookshotBulletSnapshot bullet{};
};

struct HookshotHandle {
  uptr link = 0;
  uptr bucket = 0;
  uptr rec = 0;
  uptr hook = 0;
  uptr comp = 0;
  std::array<uptr, kHookshotStates> states{};
  uptr bullet = 0;
  uptr body = 0;
  uptr query = 0;
  u32 key = 0;
  bool shot_active = false;  // rec+0xD8: a shot is out
};

enum class HookshotError : u8 {
  Unsupported = 0,
  NoLink,
  NoRecord,
  ActiveShot,
  InvalidSnapshot,
  InvalidHook,
  InvalidComponent,
  InvalidBullet,
  InvalidQuery,
  UnresolvedRef,
  BindFailed,
  MoveFailed,
  BulletFailed,
};

std::string_view hookshot_error_str(HookshotError e) noexcept;

// Looks up Link's Shootable manager record 0 for `key` (kLongshotKey / kHookshotKey).
uptr hookshot_weapon_record(const GameEnv& env, u32 key) noexcept;

// Whether the active build has all offsets required to apply hookshot storage state (1.0.0).
bool hookshot_apply_supported(const GameEnv& env) noexcept;

// Validates and resolves all live pointers for record 0 of `key` without mutating game memory.
std::optional<HookshotHandle> resolve_hookshot(const GameEnv& env, u32 key) noexcept;

// Captures a live hookshot record into `HookshotRecordSnapshot` (tracked_storage left false).
std::optional<HookshotRecordSnapshot> capture_hookshot(const GameEnv& env, const HookshotHandle& h) noexcept;

// Preflights `snap` against `h`, resolves actor references, then commits the state to game memory.
Result<void, HookshotError> apply_hookshot(const GameEnv& env, const HookshotHandle& h,
                                           const HookshotRecordSnapshot& snap,
                                           bool allow_session_refs = false) noexcept;

// High-level helper: synthesizes and applies HSS at `pos` on the preferred live hookshot weapon.
// Returns the weapon key (kLongshotKey / kHookshotKey) on success.
Result<u32, HookshotError> set_hookshot_storage_at(const GameEnv& env, Vec3 pos) noexcept;

}  // namespace gz::game
