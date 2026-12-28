#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "core/math.hpp"
#include "core/types.hpp"
#include "game/phive.hpp"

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
// Distinguish a genuinely empty/lazily created record from a failed read.
// The distinction matters before the first shot; never infer absence from
// an unreadable table or an invalid record pointer.
enum class HookshotRecordPresence : u8 { Unknown, Absent, Present };
HookshotRecordPresence hookshot_record_presence(const GameEnv& env,u32 key) noexcept;

// A controller/point snapshot: confirmed storage or a provisional load candidate.
// Identities are compared against fresh reads, never dereferenced from this
// snapshot; any real shot clears it. A provisional point requires a completed
// save-load handshake before it can be used as storage continuity.
struct HookshotStorageContinuity {
  uptr rec=0, bullet=0;
  Vec3 pos{};
};

// Structural evidence for an interrupted shot during a save load. The
// native controller can retain its old velocity until the load completes.
// This does NOT confirm storage; only read_hookshot_storage may do that.
// Caller must establish the save-load event, match the captured point and
// identity, then require the usual live checks including zero velocity.
std::optional<HookshotStorageContinuity> read_hookshot_load_candidate(
    const GameEnv& env, uptr rec) noexcept;

// The hook can hold storage even in empty space. Contact says only whether the controller
// has a live collision entry. Hookable is a provisional prediction, not a verified material ID.
struct HookshotStorage {
  enum State : u8 { Empty, Held, Unknown };
  State state = Empty;
  std::optional<Vec3> pos{};
  std::optional<bool> contact{};
  std::optional<bool> hookable{};  // material classification, not an actor-specific pull guarantee
  uptr bullet_identity=0; // only populated on a live, verified held controller
};

// Read record 0 returned by hookshot_weapon_record. On builds without the controller
// layout, use the original shot history and leave contact unknown.
HookshotStorage read_hookshot_storage(const GameEnv& env, uptr rec, bool history, bool trace = false,
    const HookshotStorageContinuity* continuity=nullptr) noexcept;

// Snapshot for transition investigation only. Read each condition even
// when the ordinary storage detector exits early. Pointer values are
// identities, not retained live references; missing reads remain unknown.
struct HookshotStorageProbe {
  struct Signals {
    HookshotRecordPresence presence=HookshotRecordPresence::Unknown;
    uptr rec=0, hook=0, component=0, bullet=0, body=0, contact_set=0;
    std::optional<u8> active, ready, state, flags, cached_flags, cached_ready;
    std::optional<u32> rec_mode, rec_phase, component_state, enabled, mode;
    std::optional<bool> suppressed, zero_velocity;
    bool operator==(const Signals&) const noexcept = default;
  } signals{};
  std::optional<Vec3> start, target, cached_target, hook_pos, bullet_pos, velocity;
  std::optional<u64> body_flags, pending_mask;
  std::optional<u32> pending_value;
};

// No native calls, contact queries or writes; resolve each identity anew.
HookshotStorageProbe read_hookshot_storage_probe(const GameEnv& env,u32 key) noexcept;

// Optional diagnostic data for pre-shot aiming. Record/query values can be stale
// when idle; none of these alone is a collision prediction.
struct HookshotAimQuery {
  u16 status = 0;
  Vec3 origin{};
  Vec3 direction{};
  std::array<u8, 0x32> result{};
};

struct HookshotAimSample {
  uptr rec = 0;  // identity only
  u32 key = 0;
  u8 active = 0;
  u8 state = 0;
  u8 ready = 0;
  u8 flags = 0;
  Vec3 start{};
  Vec3 target{};
  Vec3 direction{};
  bool record_pose_valid=true; // idle uninitialised vectors need not hide controller identity
  std::optional<std::array<u32, 24>> record_words{};  // +0x58..0xB7, raw candidate fields
  std::optional<Vec3> hook_pos{};
  std::optional<Vec3> cached_target{};
  std::optional<Vec3> cached_direction{};
  std::optional<HookshotAimQuery> query{};
  std::optional<HssCapsuleGeometry> capsule{};  // copied dimensions only
  uptr native_body = 0, native_actor = 0; // validated identities for owner comparison
  uptr native_bullet = 0;  // validated by find_bullet; identity only
  uptr native_contact_set = 0;  // identity only, matched by passive observers
  std::optional<Vec3> bullet_pos{};
  std::optional<u32> bullet_enabled{};
  std::optional<u32> bullet_mode{};
  std::optional<bool> bullet_contact{};
  std::optional<bool> bullet_hookable{};
};

// A completed climb/fall can leave the record's ready byte clear even
// though the live hook controller is idle. This is an aim-only gate, not
// evidence of storage or permission to modify the weapon.
bool hookshot_aim_ready(const HookshotAimSample& sample) noexcept;

// Empirical point, not the native animation's future transform.
// The optional right bone enables the bounded, independently validated
// two-bone correction; callers without it keep the previous estimate.
struct CameraPose;
struct LinkState;
// Link can keep the hookshot in hand after cancelling aim. Require the
// actual item trigger (ZR in the observed game) in addition to his state.
bool hookshot_aiming(const LinkState& state, u32 game_buttons) noexcept;

struct HookshotBodyCapsule {
  Vec3 a{}, b{};
  f32 radius=0;
  bool stored=false;
};
// Read the verified native shape and the current controller pose. No writes,
// no collision query, and no persistent game pointers.
std::optional<HookshotBodyCapsule> read_hookshot_body(const GameEnv& env,u32 key,
    const HookshotStorageContinuity* continuity=nullptr) noexcept;
// Same identity-rotation capsule as the native stationary ordered query.
std::optional<HookshotBodyCapsule> hookshot_stationary_capsule(Vec3 center,HssCapsuleGeometry geometry,
                                                             bool stored=false) noexcept;
// The native collision dispatcher packs the controller's row-major rotation
// into a 3x4 matrix. Validate the basis before transforming the local capsule.
std::optional<HookshotBodyCapsule> hookshot_pose_capsule(const HookshotBulletPose& pose,
    HssCapsuleGeometry geometry,bool stored=false) noexcept;
std::optional<Vec3> estimate_hookshot_storage_point(Vec3 feet, const CameraPose& camera,
                                                   const std::array<f32, 12>& weapon_l,
                                                   const std::array<f32, 12>* weapon_r = nullptr,
                                                   bool refine_pose = false) noexcept;

std::optional<HookshotAimSample> read_hookshot_aim(const GameEnv& env, u32 key, bool include_diagnostics = false) noexcept;
void trace_hookshot_aim(const HookshotAimSample& sample) noexcept;
// Inventory Link's HitCheck table, if present; dump only the known query layout.
void trace_link_aim_queries(const GameEnv& env, bool inventory) noexcept;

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

// Markers use the preferred weapon. For load storage pass the weapon that actually fired:
// its target is a world point, independent of anything the setup shot attached to.
// Returns the weapon key (kLongshotKey / kHookshotKey) on success.
Result<u32, HookshotError> set_hookshot_storage_at(const GameEnv& env, Vec3 pos,
                                                std::optional<u32> load_weapon = std::nullopt) noexcept;

// Refresh just the moved, idle Bullet under the native Bullet manager semaphore.
// Call on the game thread while the item wheel has stopped the physics update.
std::optional<HookshotStorage> refresh_paused_hookshot_contacts(const GameEnv& env, u32 key,
                                                               Vec3 pos) noexcept;

}  // namespace gz::game
