#include "game/hookshot.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <type_traits>

#include "core/binary.hpp"
#include "core/string.hpp"
#include "game/actors.hpp"
#include "game/camera.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/hss_native_material.hpp"
#include "game/hss_release_pose.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "game/pouch.hpp"
#include "platform/buttons.hpp"
#include "platform/log.hpp"
#include "platform/memory.hpp"

namespace gz::game {

static_assert(std::is_trivially_copyable_v<HookshotRecordSnapshot>);

namespace {

constexpr std::array<u16, kHookshotStates> kStateSize = {0x68, 0x58, 0x110, 0x78, 0x90, 0x68};
constexpr u32 kHitCheckKey = 0x72CE0D7Bu;
constexpr u32 kBulletKey = 0x59F6B911u;
constexpr u32 kBulletModeHook = 2u;
constexpr uptr kMaxVtableOff = 0x6000000u;

constexpr std::array<f32, 9> kIdentity3x3 = {
    1.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 1.0f,
};

namespace actor_off {
constexpr u32 kRuntimeId = 0x18;
constexpr u32 kState = 0x2C;
constexpr u32 kMaxState = 7u;
constexpr usize kMappedSize = 0x3E0;
}  // namespace actor_off

namespace link_off {
constexpr usize kHandleSize = 0x18;
constexpr u32 kSlotPtr = 0x08;
constexpr u32 kRuntimeId = 0x10;
constexpr u32 kFlags = 0x16;
constexpr u32 kEmptyId = 0xFFFFFFFFu;
constexpr usize kSlotSize = 0x50;
constexpr u32 kSlotActor = 0x40;
constexpr u32 kSlotRuntimeId = 0x48;
}  // namespace link_off

// Link's Shootable manager: [[link+components]+0x3D8] holds the weapon buckets.
namespace bucket_off {
constexpr u32 kComponentsAi = 0x3D8;
constexpr u32 kAiBuckets = 0x20;
constexpr u32 kAiBucketCount = 0x2C;
constexpr usize kStride = 0x38;
constexpr u32 kMaxBuckets = 64;
constexpr u32 kRecordCount = 0x08;
constexpr u32 kRecords = 0x10;
constexpr u32 kTail = 0x24;
constexpr usize kTailField = 0x04;  // within the tail
}  // namespace bucket_off

namespace rec_off {
constexpr u32 kMode = 0x10;
constexpr u32 kHookLink = 0x20;
constexpr u32 kAttachLink = 0x38;
constexpr u32 kBone = 0x50;
constexpr u32 kScalarBlock = 0x58;
constexpr u32 kScalarBlockLen = 0xA0;
constexpr usize kDir = 0x7C;
constexpr usize kPhase = 0xBC;
constexpr usize kFlagCC = 0xCC;
constexpr usize kFlagD0 = 0xD0;
constexpr usize kFlagD4 = 0xD4;
constexpr usize kFlags = 0xD9;
constexpr u8 kStorageBit = 0x20;  // required by the stored-shot path on 1.0.0
constexpr usize kFlagDA = 0xDA;
constexpr usize kRequest = 0xDF;
constexpr usize kFlagF4 = 0xF4;
}  // namespace rec_off

namespace comp_off {
constexpr u32 kSlot = 0x3D0;
constexpr usize kSize = 0x2A4;
constexpr u32 kOwner = 0x18;
constexpr u32 kFlags = 0x20;
constexpr u32 kActiveStateIdx = 0x24;
constexpr u32 kActiveStatePtr = 0x30;
constexpr u32 kStates = 0x38;
constexpr u32 kType = 0xD8;
constexpr u32 kExpectedType = 7u;
constexpr u32 kVectorsA = 0x100;
constexpr u32 kVectorsB = 0x12C;
constexpr u32 kCachedRecord = 0x168;
constexpr u32 kTail = 0x260;
constexpr u32 kMotion = 0x264;
}  // namespace comp_off

namespace state_off {
constexpr usize kFlightIndex = 2;
constexpr u32 kOwner = 0x18;
constexpr u32 kComp = 0x48;
constexpr usize kIdleTimer = 0x08;
constexpr usize kIdleFlag = 0x60;
constexpr usize kReadyTimer = 0x10;
constexpr u32 kFlightHitLink = 0xF8;
}  // namespace state_off

namespace query_off {
constexpr u32 kTableSlot = 0x338;
constexpr u32 kTableRows = 0x20;
constexpr u32 kTableCount = 0x2C;
constexpr usize kRowStride = 0x10;
constexpr u32 kRowQueryPtr = 0x08;
constexpr u32 kMaxRows = 256u;
constexpr usize kSize = 0xDA;
constexpr u32 kOrigin = 0x4C;
constexpr u32 kDirection = 0x58;
constexpr u32 kStatus = 0x94;
constexpr u32 kResult = 0xA8;
constexpr usize kResultSize = 0x32;
constexpr u32 kResultBodyId = 0xD0;
constexpr u32 kInvalidBodyId = 0xFFFFFFFFu;
}  // namespace query_off

namespace bullet_off {
constexpr u32 kPhysCompSlot = 0x50;
constexpr usize kPhysCompSize = 0x40;
constexpr u32 kRootOffset = 0x20;
constexpr u32 kTablePtr = 0xE0;
constexpr u32 kTableCount = 0x08;
constexpr u32 kTableRows = 0x10;
constexpr usize kRowStride = 0x18;
constexpr u32 kRowKey = 0x08;
constexpr u32 kMaxRows = 64u;
constexpr u32 kBodyPtr = 0x190;
constexpr usize kBodySize = 0x178;
constexpr usize kBulletSize = 0x138;
constexpr u32 kContactsPtr = 0xF0;
constexpr usize kContactsSize = 0xA5;
constexpr u32 kEnabledFlags = 0x48;
constexpr u32 kCurrMotion = 0x4C;
constexpr u32 kPrevMotion = 0x94;
constexpr u32 kMode = 0xF8;
constexpr u32 kBodyPendingPtr = 0x60;
constexpr u32 kBodyFlags = 0x70;
constexpr u64 kBodySuppressedBit = 1ull << 11;
constexpr usize kPendingSize = 0x108;
constexpr u32 kPendingValue = 0xF8;
constexpr u32 kPendingMask = 0x100;
constexpr u64 kPendingSuppressedBit = 1ull << 19;
}  // namespace bullet_off

// The named Bullet controller's contact set. See the 1.0.0 hstrace diagnostics
// and fixtures referenced in docs/HOOKSHOT-STORAGE.md. The two array layouts share a
// stride. Mode 2 can also link entries through an embedded list node.
namespace contact_off {
constexpr u32 kMode = 0xA0;
constexpr u32 kLinked = 0xA4;
constexpr u32 kHead = 0x60;
constexpr u32 kNext = 8;
constexpr u32 kNodeOffset = 0x74;
constexpr u32 kMaxNodeOffset = 0x400;
constexpr usize kEntrySize = 0x10;
constexpr usize kPairSize = 0x70;
constexpr u32 kMaxEntries = 256;
constexpr usize kWalkLimit = 16;
}  // namespace contact_off

struct Slice {
  u32 off;
  u32 len;
};

constexpr std::array<Slice, 2> kRecordSlices{{
    {rec_off::kMode, 4u},
    {rec_off::kScalarBlock, rec_off::kScalarBlockLen},
}};

// The byte ranges of state object `index` that are captured and restored; the Flight state's last
// range runs to the end of the snapshot buffer.
std::array<Slice, 3> state_slices(usize index) noexcept {
  const u32 end = (index == state_off::kFlightIndex) ? static_cast<u32>(kHookshotRecordSize)
                                                     : static_cast<u32>(kStateSize[index]);
  return {{{0x08u, 0x10u}, {0x20u, 0x21u}, {0x50u, end - 0x50u}}};
}

// The ShootableComponent byte ranges copied verbatim between the component and its snapshot.
template <typename Comp>
auto comp_fields(Comp& c) noexcept {
  using B = std::conditional_t<std::is_const_v<Comp>, const u8, u8>;
  struct Field {
    u32 off;
    std::span<B> bytes;
  };
  return std::array<Field, 5>{{
      {comp_off::kVectorsA, c.vectors_a},
      {comp_off::kVectorsB, c.vectors_b},
      {comp_off::kMotion, c.motion},
      {comp_off::kFlags, bytes_of(c.flags)},
      {comp_off::kTail, c.tail},
  }};
}

// Persistent .bss storage, one per weapon, for restored bone names when a snapshot's bone string
// differs from the live pointer in rec+0x50 / cached+0x50.
std::array<std::array<char, kHookshotBoneMax>, kHookshotWeapons.size()> g_restored_bone{};
std::array<std::array<char, kHookshotBoneMax>, kHookshotWeapons.size()> g_restored_cached_bone{};

template <usize Off, typename T, usize N>
  requires std::is_trivially_copyable_v<T>
void put_at(std::array<u8, N>& buf, const T& val) noexcept {
  static_assert(Off + sizeof(T) <= N);
  store_le(buf.data() + Off, val);
}

bool mapped(const GameEnv& env, uptr addr, usize len, bool write) noexcept {
  if (!env.mem || !aligned_ptr(addr))
    return false;
  return env.mem->is_mapped(addr, len,
                            write ? platform::MemPerm::ReadWrite : platform::MemPerm::Read);
}

u32 vtable_off(const GameEnv& env, uptr obj) noexcept {
  if (!env.valid() || obj < 0x1000u)
    return 0;
  const uptr vt = env.read_ptr(obj);
  if (vt < env.main_base || vt - env.main_base >= kMaxVtableOff)
    return 0;
  return static_cast<u32>(vt - env.main_base);
}

bool read_bytes_ok(const GameEnv& env, uptr addr, std::span<u8> dst) noexcept {
  return env.mem && env.mem->read_bytes(addr, dst).has_value();
}

bool write_bytes_ok(const GameEnv& env, uptr addr, std::span<const u8> src) noexcept {
  return env.mem && env.mem->write_bytes(addr, src).has_value();
}

bool read_slices(const GameEnv& env, uptr base, std::span<u8> dst,
                 std::span<const Slice> slices) noexcept {
  for (const Slice s : slices) {
    if (!read_bytes_ok(env, base + s.off, dst.subspan(s.off, s.len)))
      return false;
  }
  return true;
}

bool write_slices(const GameEnv& env, uptr base, std::span<const u8> src,
                  std::span<const Slice> slices) noexcept {
  for (const Slice s : slices) {
    if (!write_bytes_ok(env, base + s.off, src.subspan(s.off, s.len)))
      return false;
  }
  return true;
}

// Reads the guest string at `addr` into `dst`, zero-padded; false if it does not fit with its NUL.
template <usize N>
bool read_cstr_into(const GameEnv& env, uptr addr, std::array<char, N>& dst) noexcept {
  dst = {};
  const auto s = env.read_cstr<N + 1>(addr);
  if (!s || s->size() >= N)
    return false;
  copy_to_array(dst, s->view());
  return true;
}

bool str_terminated(std::span<const char> s) noexcept {
  return std::ranges::contains(s, '\0');
}

bool finite_f32(f32 v) noexcept {
  return (std::bit_cast<u32>(v) & 0x7F800000u) != 0x7F800000u;
}

bool all_finite(std::span<const f32> xs) noexcept {
  return std::ranges::all_of(xs, finite_f32);
}

bool vec_finite(Vec3 v) noexcept {
  return finite_f32(v.x) && finite_f32(v.y) && finite_f32(v.z);
}

bool is_zero(Vec3 v) noexcept {
  return v.x == 0.0f && v.y == 0.0f && v.z == 0.0f;
}

// The first of `count` rows of `stride` bytes at `rows` whose u32 at `key_off` is `key`; 0 if none,
// or if `count` is 0, over `max` or the rows are unmapped.
uptr find_row(const GameEnv& env, uptr rows, u32 count, u32 max, usize stride, u32 key_off,
              u32 key) noexcept {
  if (!count || count > max || !mapped(env, rows, static_cast<usize>(count) * stride, false))
    return 0;
  for (u32 i = 0; i < count; ++i) {
    const uptr row = rows + static_cast<usize>(i) * stride;
    if (env.read_or<u32>(row + key_off) == key)
      return row;
  }
  return 0;
}

bool actor_slot_matches(const GameEnv& env, uptr actor, uptr slot) noexcept {
  return mapped(env, slot, link_off::kSlotSize, false) &&
         env.read_ptr(slot + link_off::kSlotActor) == actor &&
         env.read_or<u32>(slot + link_off::kSlotRuntimeId) == env.read_or<u32>(actor + actor_off::kRuntimeId);
}

uptr find_bucket(const GameEnv& env, uptr link, u32 key) noexcept {
  const uptr ai = link ? env.follow(link, {off::kActorComponents, bucket_off::kComponentsAi}).value_or(0) : 0;
  if (!ai)
    return 0;
  return find_row(env, env.read_ptr(ai + bucket_off::kAiBuckets), env.read_or<u32>(ai + bucket_off::kAiBucketCount),
                  bucket_off::kMaxBuckets, bucket_off::kStride, 0, key);
}

uptr linked_actor(const GameEnv& env, uptr handle) noexcept {
  if (!mapped(env, handle, link_off::kHandleSize, false))
    return 0;
  const u32 id = env.read_or<u32>(handle + link_off::kRuntimeId, link_off::kEmptyId);
  const uptr slot = env.read_ptr(handle + link_off::kSlotPtr);
  if (id == link_off::kEmptyId || !mapped(env, slot, link_off::kSlotSize, false) ||
      env.read_or<u32>(slot + link_off::kSlotRuntimeId) != id) {
    return 0;
  }
  const uptr actor = env.read_ptr(slot + link_off::kSlotActor);
  if (!mapped(env, actor, actor_off::kMappedSize, false))
    return 0;
  if (env.read_or<u32>(actor + actor_off::kRuntimeId) != id ||
      env.read_or<u32>(actor + actor_off::kState) >= actor_off::kMaxState) {
    return 0;
  }
  return actor;
}

// Record 0 of weapon bucket `b`; 0 if it has none or it is unmapped.
uptr bucket_record(const GameEnv& env, uptr b, bool write) noexcept {
  const uptr rec = (b && env.read_or<u32>(b + bucket_off::kRecordCount)) ? env.read_ptr(b + bucket_off::kRecords) : 0;
  return mapped(env, rec, kHookshotRecordSize, write) ? rec : 0;
}

uptr find_component(const GameEnv& env, uptr hook, std::array<uptr, kHookshotStates>& out_states) noexcept {
  const uptr c = env.follow(hook, {off::kActorComponents, comp_off::kSlot}).value_or(0);
  if (!mapped(env, c, comp_off::kSize, true) ||
      env.read_ptr(c + comp_off::kOwner) != hook ||
      env.read_or<u32>(c + comp_off::kType) != comp_off::kExpectedType ||
      !vtable_off(env, c)) {
    return 0;
  }
  for (usize i = 0; i < kHookshotStates; ++i) {
    const uptr s = env.read_ptr(c + comp_off::kStates + i * 8);
    if (!mapped(env, s, kStateSize[i], true) ||
        env.read_ptr(s + state_off::kOwner) != hook ||
        env.read_ptr(s + state_off::kComp) != c ||
        !vtable_off(env, s)) {
      return 0;
    }
    out_states[i] = s;
  }
  const u32 active = env.read_or<u32>(c + comp_off::kActiveStateIdx, link_off::kEmptyId);
  if (active >= kHookshotStates || env.read_ptr(c + comp_off::kActiveStatePtr) != out_states[active])
    return 0;
  return c;
}

uptr find_hitcheck(const GameEnv& env, uptr hook, bool write = true) noexcept {
  if (!env.valid() || !env.build->hs_vt_hitcheck)
    return 0;
  const uptr table = env.follow(hook, {off::kActorComponents, query_off::kTableSlot}).value_or(0);
  const uptr row = table ? find_row(env, env.read_ptr(table + query_off::kTableRows),
                                    env.read_or<u32>(table + query_off::kTableCount), query_off::kMaxRows,
                                    query_off::kRowStride, 0, kHitCheckKey)
                         : 0;
  if (!row)
    return 0;
  const uptr q = env.read_ptr(row + query_off::kRowQueryPtr);
  return mapped(env, q, query_off::kSize, write) && env.has_vtable(q, *env.build->hs_vt_hitcheck) ? q : 0;
}

bool hitcheck_is_empty(const GameEnv& env, uptr q) noexcept {
  if (!q || env.read_or<u16>(q + query_off::kStatus, 1) != 0 ||
      env.read_or<u32>(q + query_off::kResultBodyId) != query_off::kInvalidBodyId) {
    return false;
  }
  std::array<u8, query_off::kResultSize> buf{};
  if (!read_bytes_ok(env, q + query_off::kResult, buf))
    return false;
  constexpr usize kBodyIdRel = query_off::kResultBodyId - query_off::kResult;
  for (usize i = 0; i < buf.size(); ++i) {
    if ((i < kBodyIdRel || i >= kBodyIdRel + 4) && buf[i] != 0)
      return false;
  }
  return true;
}

uptr bullet_physics_root(const GameEnv& env, uptr hook) noexcept {
  return env.follow(hook, {off::kActorComponents, bullet_off::kPhysCompSlot,
                          bullet_off::kRootOffset}).value_or(0);
}

uptr find_bullet(const GameEnv& env, uptr hook, uptr& out_body, bool write = true) noexcept {
  out_body = 0;
  if (!env.valid() || !env.build->hs_vt_bullet)
    return 0;
  const uptr root = bullet_physics_root(env, hook);
  const uptr table = root ? env.read_ptr(root + bullet_off::kTablePtr) : 0;
  const uptr row = table ? find_row(env, env.read_ptr(table + bullet_off::kTableRows),
                                    env.read_or<u32>(table + bullet_off::kTableCount), bullet_off::kMaxRows,
                                    bullet_off::kRowStride, bullet_off::kRowKey, kBulletKey)
                         : 0;
  if (!row)
    return 0;
  const uptr bullet = env.read_ptr(row);
  const uptr body = env.read_ptr(root + bullet_off::kBodyPtr);
  if (!mapped(env, bullet, bullet_off::kBulletSize, write) ||
      !env.has_vtable(bullet, *env.build->hs_vt_bullet) ||
      !mapped(env, body, bullet_off::kBodySize, write) || !vtable_off(env, body)) {
    return 0;
  }
  // Keep the writer's original preflight. An unreadable contact set alone must
  // not hide an otherwise readable stored hook from the read-only probe.
  if (write && !mapped(env, env.read_ptr(bullet + bullet_off::kContactsPtr), bullet_off::kContactsSize, true))
    return 0;
  out_body = body;
  return bullet;
}

// Follow the exact two pure getters used by the native narrow-phase call:
// wrapper vtable +60 -> ldr x0,[x0,#e0]; handle vtable +10 -> ldr x0,[x0,#8].
// Read and validate the pointers; do not call virtuals or retain a live shape.
std::optional<HssCapsuleGeometry> read_native_hookshot_capsule(const GameEnv& env, uptr bullet) noexcept {
  if (env.build->revision != 65536) return std::nullopt;
  const uptr wrapper = env.read_ptr(bullet + 0xe8);
  if (!wrapper || !env.has_vtable(wrapper, 0x4bcbd60u) ||
      env.read_ptr(env.main_base + 0x4bcbd60u + 0x60u) != env.main_base + 0x48d1d0u) return std::nullopt;
  const uptr handle = env.read_ptr(wrapper + 0xe0);
  const uptr handle_vt = handle ? env.read_ptr(handle) : 0;
  if (!handle_vt || env.read_ptr(handle_vt + 0x10u) != env.main_base + 0x5836e0u) return std::nullopt;
  const uptr data = env.read_ptr(handle + 8);
  if (!data || !env.has_vtable(data, 0x482f5d0u) || !mapped(env, data, 0xb0, false)) return std::nullopt;
  const auto bytes = env.read_opt<std::array<u8, 0xb0>>(data);
  if (!bytes) return std::nullopt;
  const auto cap = decode_hss_native_capsule(*bytes);
  return cap ? cap->aligned_geometry() : std::nullopt;
}

// Read-only diagnostic; emit once per distinct shape/vtable/function tuple.
void trace_hss_shape(const GameEnv& env, uptr bullet) noexcept {
  const uptr shape = env.read_ptr(bullet + 0xE8);
  if (!mapped(env, shape, sizeof(uptr), false)) return;
  const uptr vt = env.read_ptr(shape);
  if (!mapped(env, vt, 0x80, false)) return;
  const uptr fn = env.read_ptr(vt + 0x78);
  static uptr last_shape = 0, last_vt = 0, last_fn = 0;
  if (shape == last_shape && vt == last_vt && fn == last_fn) return;
  last_shape = shape; last_vt = vt; last_fn = fn;
  platform::log_printf("HSS shape: ptr=%llx vt=%llx", (unsigned long long)shape,
                       (unsigned long long)vt);
  platform::log_printf("HSS shape: vt_off=%08x fn78_off=%08x", vtable_off(env, shape),
                       env.in_main_code(fn) ? static_cast<u32>(fn-env.main_base) : 0u);
  platform::log_printf("HSS shape: fn78=%llx bullet=%llx", (unsigned long long)fn,
                       (unsigned long long)bullet);
  for (u32 off = 0; off < 0xE0; off += 8) {
    const auto word = env.read_opt<u64>(shape + off);
    if (!word) break;
    platform::log_printf("HSS shape: +%02x = %016llx", off, (unsigned long long)*word);
  }
  // Geometry layout observed in game 1.0.0 bounding-box implementation.
  if (!env.in_main_code(fn) || fn - env.main_base != 0x37FF520) return;
  if (!mapped(env, shape, 0xDC, false)) {
    platform::log_printf("HSS geometry: shape range unavailable");
    return;
  }
  const auto scale = env.read_opt<float>(shape + 0x10);
  const auto ax = env.read_opt<float>(shape + 0xC0);
  const auto ay = env.read_opt<float>(shape + 0xC4);
  const auto az = env.read_opt<float>(shape + 0xC8);
  const auto bx = env.read_opt<float>(shape + 0xCC);
  const auto by = env.read_opt<float>(shape + 0xD0);
  const auto bz = env.read_opt<float>(shape + 0xD4);
  const auto radius = env.read_opt<float>(shape + 0xD8);
  if (scale && ax && ay && az && bx && by && bz && radius) {
    platform::log_printf("HSS geometry: scale=%.9g radius_raw=%.9g", *scale, *radius);
    platform::log_printf("HSS geometry: endpoint A %.9g %.9g %.9g", *ax, *ay, *az);
    platform::log_printf("HSS geometry: endpoint B %.9g %.9g %.9g", *bx, *by, *bz);
  } else {
    platform::log_printf("HSS geometry: field read failed");
  }
}

// Bounded read-only diagnostic. Values are raw, not interpreted as material flags.
void dump_contact_words(const GameEnv& env, const char* label, uptr addr, usize size) noexcept {
  if (!mapped(env, addr, size, false)) return;
  for (usize off = 0; off + 16 <= size; off += 16) {
    const auto a = env.read_opt<u64>(addr + off);
    const auto b = env.read_opt<u64>(addr + off + 8);
    if (a && b)
      platform::log_printf("HSS live: %s %llx +%03x %016llx %016llx", label,
          static_cast<unsigned long long>(addr), static_cast<unsigned>(off),
          static_cast<unsigned long long>(*a), static_cast<unsigned long long>(*b));
  }
}

std::optional<bool> bullet_contact(const GameEnv& env, uptr bullet, std::optional<bool>& hookable, bool trace = false) noexcept {
  using namespace contact_off;
  const uptr set = env.read_ptr(bullet + bullet_off::kContactsPtr);
  if (!mapped(env, set, bullet_off::kContactsSize, false))
    return std::nullopt;
  const u32 mode = env.read_or<u32>(set + kMode);
  if (mode != 1 && mode != 2)
    return std::nullopt;
  const auto linked = env.read_opt<u8>(set + kLinked);
  if (mode == 2 && !linked)
    return std::nullopt;
  if (trace) dump_contact_words(env, "set", set, 0xA0);
  usize dumped = 0;
  bool first_seen = false;
  bool ordered_seen = false, ordered_readable = true;
  std::optional<bool> first_prediction;
  const auto finish = [&](bool complete) noexcept {
    if (complete) hookable = first_prediction;
    if (trace && env.build->revision==65536 && mode==1 && !ordered_seen)
      platform::log_printf("HSS ordered live: bullet=%llx selected=0 complete=%u",(unsigned long long)bullet,unsigned(complete && ordered_readable));
  };
  enum class PairRead { Invalid, WaterVolume, Solid };
  const auto valid_pair = [&](uptr entry) noexcept {
    const uptr pair = env.read_ptr(entry);
    if (!mapped(env, pair, kPairSize, false)) return PairRead::Invalid;
    const auto tag = env.read_opt<u32>(pair + 0x44);
    // Independent read-only comparison with the actual selector. Do not
    // change the legacy first-pair result or HUD. Only report a winner
    // after every preceding entry's eligibility was readable.
    if (trace && env.build->revision==65536 && mode==1 && !ordered_seen && ordered_readable) {
      const auto ef=env.read_opt<u8>(entry+8);
      const auto pf=env.read_opt<u16>(pair+0x5c);
      if (!ef || !pf) ordered_readable=false;
      else if (hss_native_pair_eligible(*ef,*pf)) {
        const auto key=env.read_opt<u32>(pair+((*ef&1u)?0x4c:0x48));
        const auto word=env.read_opt<u32>(pair+hss_native_pair_material_offset(*ef)+0xc);
        // In the verified converters +0x60 is the bullet, not a
        // target body wrapper; a source-side winner has no target ID.
        const auto target=(*ef&1u) && (*pf&0x800u)?env.read_ptr(pair+0x68):0;
        const auto holder=target?env.read_ptr(target+0x78):0;
        const auto id=holder?env.read_opt<u64>(holder+8):std::nullopt;
        if (key && word) {
          platform::log_printf("HSS ordered live: bullet=%llx selected=1 complete=1 key=%08x material=%08x bodyKnown=%u body=%llx entry=%02x flags=%04x",
            (unsigned long long)bullet,unsigned(*key),unsigned(*word),unsigned(id.has_value()),(unsigned long long)id.value_or(0),
            unsigned(*ef),unsigned(*pf));
          ordered_seen=true;
        } else ordered_readable=false;
      }
    }
    // The native pair set can report non-solid water before the actual
    // hookable wall. Retain its raw ordered-live diagnostic above, but
    // exclude it from the HUD only when the material and volume agree.
    if (env.build->revision==65536 && env.mem) {
      const auto ef=env.read_opt<u8>(entry+8);
      const auto pf=env.read_opt<u16>(pair+0x5c);
      if (ef && pf && (*ef&1u) && (*pf&0x800u)) {
        const auto key=env.read_opt<u32>(pair+0x4c);
        const auto words=env.read_opt<std::array<u32,4>>(pair+0x38);
        const auto target=env.read_ptr(pair+0x68);
        if (key && *key==0 && words && hss_water_material(*words) && target &&
            hss_read_water_volume(*env.mem,env.main_base,target)==HssWaterVolume::Verified) {
          if (trace) platform::log_printf("HSS live: ignored verified water volume");
          return PairRead::WaterVolume;
        }
      }
    }
    if (!first_seen) {
      first_seen = true;
      // Native static-material predicate verified at main+0x2FE09D0.
      // Preserve the existing processed-pair selection until the
      // full native hit-check/actor selection is verified.
      if (tag)
        first_prediction = hss_native_material_hookable(*tag);
      if (trace) {
        const auto kind = env.read_opt<u32>(pair + 0x38);
        platform::log_printf("HSS live: first prediction %s",
            first_prediction ? (*first_prediction ? "hookable" : "clank") : "unknown");
        platform::log_printf("HSS live: flags %08x kind %08x (read flags %d kind %d)",
            static_cast<unsigned>(tag.value_or(0)), static_cast<unsigned>(kind.value_or(0)),
            static_cast<int>(tag.has_value()), static_cast<int>(kind.has_value()));
      }
    }
    if (trace && dumped++ < 4) {
      dump_contact_words(env, "entry", entry, kEntrySize);
      dump_contact_words(env, "pair", pair, kPairSize);
      // Diagnostic geometry fields inferred from live traces.
      // Keep the existing first-contact flag logic completely independent.
      const auto a = env.read_opt<Vec3>(pair + 0x00);
      const auto b = env.read_opt<Vec3>(pair + 0x0C);
      const auto normal = env.read_opt<Vec3>(pair + 0x18);
      const auto gap = env.read_opt<f32>(pair + 0x54);
      const auto material = env.read_opt<u32>(pair + 0x4C);
      if (a && b && normal && gap && material && tag &&
          a->bounded(100000.0f) && b->bounded(100000.0f) &&
          normal->bounded(1.01f) && normal->len_sq() > 0.95f &&
          normal->len_sq() < 1.05f && is_bounded(*gap, 10.0f)) {
        const Vec3 local = *a - *b;
        const f32 support = -local.dot(*normal) - *gap;
        platform::log_printf("HSS capsule native: order=%u flags=%08x material=%08x local %.5f %.5f %.5f normal %.5f %.5f %.5f gap=%.5f support=%.5f residual=%.6f",
                             unsigned(dumped - 1), unsigned(*tag), unsigned(*material),
                             double(local.x), double(local.y), double(local.z),
                             double(normal->x), double(normal->y), double(normal->z),
                             double(*gap), double(support),
                             double(support - hss_capsule_support(*normal)));
      }
      for (usize off = 0; off < kPairSize; off += sizeof(uptr)) {
        const uptr ptr = env.read_ptr(pair + off);
        if (!plausible_heap_ptr(ptr) || ptr == pair || ptr == set || ptr == bullet) continue;
        if (!mapped(env, ptr, 0x80, false)) continue;
        platform::log_printf("HSS live: pair pointer +%03x", static_cast<unsigned>(off));
        dump_contact_words(env, "target", ptr, 0x80);
      }
    }
    return PairRead::Solid;
  };
  if (mode == 1 || *linked != 1) {
    const auto count = env.read_opt<u32>(set + (mode == 1 ? 0x08 : 0x0C));
    if (!count || *count > kMaxEntries)
      return std::nullopt;
    if (*count == 0) {
      if (trace && env.build->revision==65536 && mode==1)
        platform::log_printf("HSS ordered live: bullet=%llx selected=0 complete=1",(unsigned long long)bullet);
      return false;
    }
    const uptr data = env.read_ptr(set + (mode == 1 ? 0x28 : 0x38));
    if (!mapped(env, data, *count * kEntrySize, false))
      return std::nullopt;
    bool found = false, complete = true;
    for (usize i = 0; i < *count && i < kWalkLimit; ++i) {
      switch (valid_pair(data + i * kEntrySize)) {
        case PairRead::Solid: found=true; break;
        case PairRead::WaterVolume: break;
        case PairRead::Invalid:
          complete=false;
          if (!ordered_seen) ordered_readable=false;
          break;
      }
    }
    finish(complete && *count <= kWalkLimit);
    if (found) return true;
    return complete && *count <= kWalkLimit ? std::optional<bool>(false) : std::nullopt;
  }

  const auto offset = env.read_opt<u32>(set + kNodeOffset);
  if (!offset || *offset > kMaxNodeOffset)
    return std::nullopt;
  const uptr head = set + kHead;
  uptr node = env.read_ptr(head + kNext);
  std::array<uptr, kWalkLimit> seen{};
  usize n = 0;
  bool found = false;
  while (node != head) {
    if (n == seen.size() || node < *offset || !mapped(env, node, 2 * sizeof(uptr), false) ||
        !mapped(env, node - *offset, kEntrySize, false))
      return std::nullopt;
    const auto pair=valid_pair(node - *offset);
    if (pair==PairRead::Invalid) return std::nullopt;
    found |= pair==PairRead::Solid;
    for (usize i = 0; i < n; ++i)
      if (seen[i] == node)
        return std::nullopt;
    seen[n++] = node;
    node = env.read_ptr(node + kNext);
  }
  finish(true);
  return found;
}

bool body_is_suppressed(const GameEnv& env, uptr body) noexcept {
  const uptr pending = env.read_ptr(body + bullet_off::kBodyPendingPtr);
  if (mapped(env, pending, bullet_off::kPendingSize, false) &&
      (env.read_or<u64>(pending + bullet_off::kPendingMask) & bullet_off::kPendingSuppressedBit)) {
    return (env.read_or<u32>(pending + bullet_off::kPendingValue) & 1u) != 0;
  }
  return (env.read_or<u64>(body + bullet_off::kBodyFlags) & bullet_off::kBodySuppressedBit) != 0;
}

bool capture_ref(const GameEnv& env, uptr handle, uptr link, uptr hook,
                 HookshotActorRef& out) noexcept {
  out = HookshotActorRef{};
  if (!mapped(env, handle, link_off::kHandleSize, false))
    return false;
  out.flags = env.read_or<u16>(handle + link_off::kFlags);
  if (env.read_or<u32>(handle + link_off::kRuntimeId, link_off::kEmptyId) == link_off::kEmptyId)
    return true;
  const uptr a = linked_actor(env, handle);
  if (!a)
    return false;
  if (a == link) {
    out.kind = HookshotRefKind::Link;
  } else if (a == hook) {
    out.kind = HookshotRefKind::Hook;
  } else {
    out.instance_id = actor_instance_id(a).value_or(0);
    out.kind = out.instance_id ? HookshotRefKind::Banc : HookshotRefKind::Session;
    out.runtime_id = env.read_or<u32>(a + actor_off::kRuntimeId);
    if (!read_cstr_into(env, env.read_ptr(a + off::kActorName), out.name))
      return false;
  }
  return true;
}

// The one live actor named `ref.name` whose instance ID (Banc) or runtime ID (Session) matches
// `ref`; 0 if there is none or more than one.
uptr find_unique_actor(const GameEnv& env, const HookshotActorRef& ref) noexcept {
  if (!str_terminated(ref.name))
    return 0;
  std::array<uptr, 256> actors{};
  const usize n = actors_named(cstr_view(ref.name.data(), ref.name.size()), actors);
  if (n >= actors.size())
    return 0;
  uptr found = 0;
  for (usize i = 0; i < n; ++i) {
    const uptr a = actors[i];
    if (!mapped(env, a, actor_off::kMappedSize, false) ||
        env.read_or<u32>(a + actor_off::kState) >= actor_off::kMaxState) {
      continue;
    }
    const bool ok = (ref.kind == HookshotRefKind::Banc)
                        ? (actor_instance_id(a).value_or(0) == ref.instance_id)
                        : (env.read_or<u32>(a + actor_off::kRuntimeId) == ref.runtime_id);
    if (!ok)
      continue;
    if (found)
      return 0;
    found = a;
  }
  return found;
}

bool resolve_ref(const GameEnv& env, const HookshotActorRef& ref, uptr link, uptr hook,
                 bool allow_session, uptr& out_actor) noexcept {
  out_actor = 0;
  switch (ref.kind) {
    case HookshotRefKind::Empty:
      return true;
    case HookshotRefKind::Link:
      out_actor = link;
      break;
    case HookshotRefKind::Hook:
      out_actor = hook;
      break;
    case HookshotRefKind::Session:
      if (!allow_session)
        return false;
      [[fallthrough]];
    case HookshotRefKind::Banc:
      out_actor = find_unique_actor(env, ref);
      break;
  }
  return out_actor && actor_slot_matches(env, out_actor, env.read_ptr(out_actor + off::kActorHandleEntry));
}

bool bind_actor_link(const GameEnv& env, uptr handle, uptr actor, u16 flags) noexcept {
  if (!env.valid() || !env.build->hs_actor_link_bind)
    return false;
  const bool res = call_game<bool(uptr, uptr, u32)>(env.main_base, *env.build->hs_actor_link_bind,
                                                    handle, actor, static_cast<u32>(flags));
  if (!actor)
    return env.read_or<u32>(handle + link_off::kRuntimeId) == link_off::kEmptyId;
  return res &&
         env.read_or<u32>(handle + link_off::kRuntimeId) == env.read_or<u32>(actor + actor_off::kRuntimeId) &&
         env.read_ptr(handle + link_off::kSlotPtr) == env.read_ptr(actor + off::kActorHandleEntry);
}

bool bullet_snapshot_valid(const GameEnv& env, const HookshotBulletSnapshot& b) noexcept {
  if (!b.vtable)
    return true;
  if (!env.build->hs_vt_bullet || b.vtable != *env.build->hs_vt_bullet || !b.body_vtable ||
      b.mode != kBulletModeHook) {
    return false;
  }
  return all_finite(std::bit_cast<std::array<f32, 36>>(b.motion)) &&
         is_zero(b.motion.curr.ang_vel) && is_zero(b.motion.prev.ang_vel);
}

bool snapshot_valid(const GameEnv& env, const HookshotRecordSnapshot& snap) noexcept {
  if (snap.version != kHookshotSnapshotVersion)
    return false;
  if (snap.key != kLongshotKey && snap.key != kHookshotKey)
    return false;
  if (!str_terminated(snap.bone))
    return false;
  if (!snap.have_hook)
    return true;

  const auto& comp = snap.component;
  if (!comp.vtable || comp.flags.current_state >= kHookshotStates || !str_terminated(comp.cached_bone))
    return false;
  if (!vec_finite(comp.pos) || !all_finite(comp.rot))
    return false;
  return bullet_snapshot_valid(env, snap.bullet);
}

bool apply_bone_ptr(const GameEnv& env, uptr ptr_addr, const std::array<char, kHookshotBoneMax>& bone,
                    std::array<char, kHookshotBoneMax>& slot) noexcept {
  const std::string_view want = cstr_view(bone.data(), bone.size());
  const auto existing = env.read_cstr<kHookshotBoneMax>(env.read_ptr(ptr_addr));
  if (existing && existing->view() == want)
    return true;
  copy_to_array(slot, want);
  return env.mem->write<uptr>(ptr_addr, reinterpret_cast<uptr>(slot.data())).has_value();
}

bool restore_bullet(const GameEnv& env, uptr bullet, uptr body,
                    const HookshotBulletSnapshot& snap) noexcept {
  const auto& b = *env.build;
  const auto set = [&](u32 fn, const f32* v) noexcept {
    call_game<void(uptr, const f32*)>(env.main_base, fn, bullet, v);
  };
  const auto& curr = snap.motion.curr;
  set(*b.hs_bullet_set_pos, &curr.pos.x);
  set(*b.hs_bullet_set_rot, curr.rot.data());
  set(*b.hs_bullet_set_vel, &curr.vel.x);
  set(*b.hs_bullet_set_ang_vel, &curr.ang_vel.x);
  if (!write_bytes_ok(env, bullet + bullet_off::kPrevMotion, bytes_of(snap.motion.prev)))
    return false;

  call_game<void(uptr, bool)>(env.main_base, b.cct_force_no_hit, body, snap.body_suppressed);
  if (snap.enabled)
    call_game<void(uptr)>(env.main_base, *b.hs_bullet_enable, bullet);

  HookshotBulletMotion actual{};
  if (!read_bytes_ok(env, bullet + bullet_off::kCurrMotion, bytes_of(actual)))
    return false;
  if (std::memcmp(&actual, &snap.motion, sizeof(actual)) != 0)
    return false;
  const bool actual_enabled = (env.read_or<u32>(bullet + bullet_off::kEnabledFlags) & 1u) != 0;
  return actual_enabled == snap.enabled && body_is_suppressed(env, body) == snap.body_suppressed;
}

bool capture_bullet(const GameEnv& env, const HookshotHandle& h, HookshotBulletSnapshot& out) noexcept {
  if (!h.bullet || !h.body)
    return true;
  const u32 flags = env.read_or<u32>(h.bullet + bullet_off::kEnabledFlags);
  if ((flags & ~1u) != 0)
    return false;
  out.vtable = vtable_off(env, h.bullet);
  out.body_vtable = vtable_off(env, h.body);
  out.mode = env.read_or<u32>(h.bullet + bullet_off::kMode);
  out.enabled = (flags & 1u) != 0;
  out.body_suppressed = body_is_suppressed(env, h.body);
  return read_bytes_ok(env, h.bullet + bullet_off::kCurrMotion, bytes_of(out.motion));
}

bool capture_query(const GameEnv& env, uptr query, HookshotQuerySnapshot& out) noexcept {
  if (!query || !hitcheck_is_empty(env, query))
    return true;
  out.empty_vtable = vtable_off(env, query);
  return read_bytes_ok(env, query + query_off::kOrigin, bytes_of(out.origin)) &&
         read_bytes_ok(env, query + query_off::kDirection, bytes_of(out.direction));
}

bool capture_component(const GameEnv& env, const HookshotHandle& h,
                       HookshotComponentSnapshot& out, HookshotActorRef& out_hit) noexcept {
  const uptr cached = h.comp + comp_off::kCachedRecord;
  if (!read_slices(env, cached, out.cached_record, kRecordSlices) ||
      !read_cstr_into(env, env.read_ptr(cached + rec_off::kBone), out.cached_bone) ||
      !capture_ref(env, cached + rec_off::kHookLink, h.link, h.hook, out.cached_hook) ||
      !capture_ref(env, cached + rec_off::kAttachLink, h.link, h.hook, out.cached_attachment)) {
    return false;
  }

  for (const auto& f : comp_fields(out)) {
    if (!read_bytes_ok(env, h.comp + f.off, f.bytes))
      return false;
  }
  if (!read_bytes_ok(env, h.hook + off::kActorPos, bytes_of(out.pos)) ||
      !read_bytes_ok(env, h.hook + off::kActorRot, bytes_of(out.rot))) {
    return false;
  }

  out.vtable = vtable_off(env, h.comp);
  for (usize i = 0; i < kHookshotStates; ++i) {
    out.states[i].vtable = vtable_off(env, h.states[i]);
    if (!read_slices(env, h.states[i], out.states[i].data, state_slices(i)))
      return false;
  }
  return capture_ref(env, h.states[state_off::kFlightIndex] + state_off::kFlightHitLink, h.link, h.hook,
                     out_hit);
}

struct ResolvedRefs {
  uptr attachment = 0;
  uptr hit = 0;
  uptr cached_hook = 0;
  uptr cached_attachment = 0;
};

Result<void, HookshotError> preflight_targets(const GameEnv& env, const HookshotHandle& h,
                                              const HookshotRecordSnapshot& snap) noexcept {
  if (!snap.have_hook)
    return {};
  if (!h.hook)
    return Err(HookshotError::InvalidHook);
  if (!env.has_vtable(h.comp, snap.component.vtable))
    return Err(HookshotError::InvalidComponent);
  for (usize i = 0; i < kHookshotStates; ++i) {
    if (!env.has_vtable(h.states[i], snap.component.states[i].vtable))
      return Err(HookshotError::InvalidComponent);
  }
  if (snap.bullet.vtable) {
    if (!h.bullet || !h.body || !env.has_vtable(h.bullet, snap.bullet.vtable) ||
        !env.has_vtable(h.body, snap.bullet.body_vtable) ||
        env.read_or<u32>(h.bullet + bullet_off::kMode) != snap.bullet.mode ||
        (env.read_or<u32>(h.bullet + bullet_off::kEnabledFlags) & ~1u) != 0) {
      return Err(HookshotError::InvalidBullet);
    }
  }
  if (snap.query.empty_vtable) {
    if (!h.query || !env.has_vtable(h.query, snap.query.empty_vtable))
      return Err(HookshotError::InvalidQuery);
  }
  return {};
}

Result<ResolvedRefs, HookshotError> resolve_all_refs(const GameEnv& env, const HookshotHandle& h,
                                                     const HookshotRecordSnapshot& snap,
                                                     bool allow_session) noexcept {
  ResolvedRefs refs{};
  if (!resolve_ref(env, snap.attachment, h.link, h.hook, allow_session, refs.attachment) ||
      !resolve_ref(env, snap.hit, h.link, h.hook, allow_session, refs.hit)) {
    return Err(HookshotError::UnresolvedRef);
  }
  if (snap.have_hook) {
    if (!resolve_ref(env, snap.component.cached_hook, h.link, h.hook, allow_session, refs.cached_hook) ||
        !resolve_ref(env, snap.component.cached_attachment, h.link, h.hook, allow_session,
                     refs.cached_attachment)) {
      return Err(HookshotError::UnresolvedRef);
    }
  }
  return refs;
}

bool commit_query(const GameEnv& env, uptr query, const HookshotQuerySnapshot& q) noexcept {
  std::array<u8, query_off::kResultSize> zero_res{};
  put_at<query_off::kResultBodyId - query_off::kResult>(zero_res, query_off::kInvalidBodyId);
  return write_bytes_ok(env, query + query_off::kOrigin, bytes_of(q.origin)) &&
         write_bytes_ok(env, query + query_off::kDirection, bytes_of(q.direction)) &&
         write_bytes_ok(env, query + query_off::kResult, zero_res) &&
         env.mem->write<u16>(query + query_off::kStatus, 0u).has_value();
}

Result<void, HookshotError> commit_hook_state(const GameEnv& env, const HookshotHandle& h,
                                              const HookshotRecordSnapshot& snap,
                                              const ResolvedRefs& refs, usize bslot) noexcept {
  const auto& comp = snap.component;
  if (!bind_actor_link(env, h.states[state_off::kFlightIndex] + state_off::kFlightHitLink, refs.hit,
                       snap.hit.flags)) {
    return Err(HookshotError::BindFailed);
  }

  if (snap.bullet.vtable)
    call_game<void(uptr)>(env.main_base, *env.build->hs_bullet_disable, h.bullet);

  const uptr cached = h.comp + comp_off::kCachedRecord;
  if (!bind_actor_link(env, cached + rec_off::kHookLink, refs.cached_hook, comp.cached_hook.flags) ||
      !bind_actor_link(env, cached + rec_off::kAttachLink, refs.cached_attachment,
                       comp.cached_attachment.flags)) {
    return Err(HookshotError::BindFailed);
  }

  const uptr phys = env.follow(h.hook, {off::kActorComponents, bullet_off::kPhysCompSlot}).value_or(0);
  if (!mapped(env, phys, bullet_off::kPhysCompSize, false) ||
      !call_game<bool(uptr, const f32*, const f32*, bool)>(
          env.main_base, env.build->actor_force_set_pos, phys, &comp.pos.x, comp.rot.data(), true)) {
    return Err(HookshotError::MoveFailed);
  }

  for (usize i = 0; i < kHookshotStates; ++i) {
    if (!write_slices(env, h.states[i], comp.states[i].data, state_slices(i)))
      return Err(HookshotError::InvalidComponent);
  }

  if (!apply_bone_ptr(env, cached + rec_off::kBone, comp.cached_bone, g_restored_cached_bone[bslot]) ||
      !write_slices(env, cached, comp.cached_record, kRecordSlices)) {
    return Err(HookshotError::InvalidComponent);
  }
  for (const auto& f : comp_fields(comp)) {
    if (!write_bytes_ok(env, h.comp + f.off, f.bytes))
      return Err(HookshotError::InvalidComponent);
  }
  if (!env.mem->write<uptr>(h.comp + comp_off::kActiveStatePtr, h.states[comp.flags.current_state]).has_value())
    return Err(HookshotError::InvalidComponent);

  if (snap.query.empty_vtable && !commit_query(env, h.query, snap.query))
    return Err(HookshotError::InvalidQuery);
  return {};
}

bool commit_record_state(const GameEnv& env, const HookshotHandle& h,
                         const HookshotRecordSnapshot& snap, usize bslot) noexcept {
  return apply_bone_ptr(env, h.rec + rec_off::kBone, snap.bone, g_restored_bone[bslot]) &&
         write_slices(env, h.rec, snap.record, kRecordSlices) &&
         write_bytes_ok(env, h.bucket + bucket_off::kTail, snap.bucket);
}

constexpr std::array<std::string_view, 13> kErrorStr = {
    "unsupported game version",    // Unsupported
    "Link not loaded",             // NoLink
    "no hookshot record",          // NoRecord
    "hookshot shot in progress",   // ActiveShot
    "invalid snapshot",            // InvalidSnapshot
    "no Shootable_Hook actor",     // InvalidHook
    "invalid ShootableComponent",  // InvalidComponent
    "invalid Bullet controller",   // InvalidBullet
    "invalid HitCheck query",      // InvalidQuery
    "unresolved actor reference",  // UnresolvedRef
    "actor link bind failed",      // BindFailed
    "actor move failed",           // MoveFailed
    "bullet restore failed",       // BulletFailed
};
static_assert(kErrorStr.size() == static_cast<usize>(HookshotError::BulletFailed) + 1);

}  // namespace

std::string_view hookshot_error_str(HookshotError e) noexcept {
  const auto i = static_cast<usize>(e);
  return i < kErrorStr.size() ? kErrorStr[i] : "unknown error";
}

uptr hookshot_weapon_record(const GameEnv& env, u32 key) noexcept {
  return env ? bucket_record(env, find_bucket(env, link_actor(), key), false) : 0;
}

HookshotRecordPresence hookshot_record_presence(const GameEnv& env,u32 key) noexcept {
  using P=HookshotRecordPresence;
  if (!env || (key!=kHookshotKey && key!=kLongshotKey)) return P::Unknown;
  const uptr link=link_actor();
  if (!link) return P::Unknown;
  const auto comps=env.read_opt<uptr>(link+off::kActorComponents);
  if (!comps || !*comps) return P::Unknown;
  const auto ai=env.read_opt<uptr>(*comps+bucket_off::kComponentsAi);
  if (!ai) return P::Unknown;
  if (!*ai) return P::Absent;
  const auto count=env.read_opt<u32>(*ai+bucket_off::kAiBucketCount);
  if (!count || *count>bucket_off::kMaxBuckets) return P::Unknown;
  if (!*count) return P::Absent;
  const auto rows=env.read_opt<uptr>(*ai+bucket_off::kAiBuckets);
  if (!rows || !mapped(env,*rows,usize(*count)*bucket_off::kStride,false)) return P::Unknown;
  uptr found=0;
  for (u32 i=0;i<*count;++i) {
    const uptr row=*rows+usize(i)*bucket_off::kStride;
    const auto id=env.read_opt<u32>(row);
    if (!id) return P::Unknown;
    if (*id==key) {
      if (found) return P::Unknown;
      found=row;
    }
  }
  if (!found) return P::Absent;
  const auto n=env.read_opt<u32>(found+bucket_off::kRecordCount);
  if (!n) return P::Unknown;
  if (!*n) return P::Absent;
  const auto rec=env.read_opt<uptr>(found+bucket_off::kRecords);
  return rec && mapped(env,*rec,kHookshotRecordSize,false)?P::Present:P::Unknown;
}

std::optional<HookshotStorageContinuity> read_hookshot_load_candidate(
    const GameEnv& env, uptr rec) noexcept {
  if (!env || !rec || env.build->revision!=65536 || !env.build->hs_vt_bullet)
    return std::nullopt;
  const auto active=env.read_opt<u8>(rec+hsoff::kRecActive);
  const auto state=env.read_opt<u8>(rec+hsoff::kRecState);
  const auto flags=env.read_opt<u8>(rec+rec_off::kFlags);
  if (active!=0 || state!=0 || !flags || !(*flags&rec_off::kStorageBit))
    return std::nullopt;
  const uptr hook=linked_actor(env,rec+rec_off::kHookLink);
  uptr body=0;
  const uptr bullet=hook?find_bullet(env,hook,body,false):0;
  if (!bullet) return std::nullopt;
  const auto enabled=env.read_opt<u32>(bullet+bullet_off::kEnabledFlags);
  const auto mode=env.read_opt<u32>(bullet+bullet_off::kMode);
  if (!enabled || !(*enabled&1u) || mode!=kBulletModeHook ||
      !body_is_suppressed(env,body)) return std::nullopt;
  const auto pose=env.read_opt<HookshotBulletPose>(bullet+bullet_off::kCurrMotion);
  if (!pose || !pose->pos.bounded(kMaxWorldCoord) || !vec_finite(pose->vel))
    return std::nullopt;
  // The velocity may still be stale here. This is not a storage verdict,
  // never reads contacts, and is only used during a save-load handshake.
  return HookshotStorageContinuity{rec,bullet,pose->pos};
}

HookshotStorage read_hookshot_storage(const GameEnv& env, uptr rec, bool history, bool trace,
    const HookshotStorageContinuity* continuity) noexcept {
  constexpr HookshotStorage unknown{.state = HookshotStorage::Unknown};
  if (!env || !rec)
    return unknown;
  const auto active = env.read_opt<u8>(rec + hsoff::kRecActive);
  const auto ready = env.read_opt<u8>(rec + hsoff::kRecReady);
  const auto state = env.read_opt<u8>(rec + hsoff::kRecState);
  if (!active || !ready || !state)
    return unknown;
  if (*active || *state)
    return {};
  // Map loads in 1.0.0 set ready=1 without consuming storage. Allow
  // the observed exception only for an unconsumed, confirmed record.
  // For older builds / ordinary ready weapons keep the original gate.
  if (*ready && (!env.build->hs_vt_bullet || !continuity ||
      continuity->rec!=rec || !continuity->bullet))
    return {};

  if (!env.build->hs_vt_bullet) {
    if (!history)
      return {};
    const auto target = env.read_opt<Vec3>(rec + hsoff::kRecTarget);
    return {.state = HookshotStorage::Held,
            .pos = target && target->bounded(kMaxWorldCoord) ? target : std::nullopt};
  }

  // A cancelled shot or climbing a net can also leave ready clear. Check the
  // live state even when the mod missed the shot (e.g. on a save load).
  const auto flags = env.read_opt<u8>(rec + rec_off::kFlags);
  if (!flags)
    return unknown;
  if (!(*flags & rec_off::kStorageBit))
    return {};
  const uptr hook = linked_actor(env, rec + rec_off::kHookLink);
  uptr body = 0;
  const uptr bullet = hook ? find_bullet(env, hook, body, false) : 0;
  if (!bullet)
    return unknown;
  const auto enabled = env.read_opt<u32>(bullet + bullet_off::kEnabledFlags);
  const auto mode = env.read_opt<u32>(bullet + bullet_off::kMode);
  if (!enabled || !mode)
    return unknown;
  if (!(*enabled & 1u) || *mode != kBulletModeHook || !body_is_suppressed(env, body))
    return {};
  const auto pose = env.read_opt<HookshotBulletPose>(bullet + bullet_off::kCurrMotion);
  if (!pose || !pose->pos.bounded(kMaxWorldCoord) || !vec_finite(pose->vel))
    return unknown;
  if (!is_zero(pose->vel))
    return {};
  // The exception is based on native controller continuity, not on a
  // cached collision result or the ready flag alone. Require matching
  // controller identity and point (1mm tolerance) while ready is set.
  if (*ready && (bullet!=continuity->bullet ||
      dist_sq(continuity->pos,pose->pos)>0.001f*0.001f))
    return {};
  if (trace) trace_hss_shape(env, bullet);
  HookshotStorage result{.state = HookshotStorage::Held, .pos = pose->pos,
                         .bullet_identity=bullet};
  result.contact = bullet_contact(env, bullet, result.hookable, trace);
  return result;
}

HookshotStorageProbe read_hookshot_storage_probe(const GameEnv& env,u32 key) noexcept {
  HookshotStorageProbe p{};
  auto& s=p.signals;
  if (!env) return p;
  s.rec=hookshot_weapon_record(env,key);
  s.presence=s.rec?HookshotRecordPresence::Present:hookshot_record_presence(env,key);
  if (!s.rec) return p;
  auto vec=[&](uptr addr) -> std::optional<Vec3> {
    const auto v=env.read_opt<Vec3>(addr);
    return v && v->bounded(kMaxWorldCoord)?v:std::nullopt;
  };
  s.active=env.read_opt<u8>(s.rec+hsoff::kRecActive);
  s.ready=env.read_opt<u8>(s.rec+hsoff::kRecReady);
  s.state=env.read_opt<u8>(s.rec+hsoff::kRecState);
  s.flags=env.read_opt<u8>(s.rec+rec_off::kFlags);
  s.rec_mode=env.read_opt<u32>(s.rec+rec_off::kMode);
  s.rec_phase=env.read_opt<u32>(s.rec+rec_off::kPhase);
  p.start=vec(s.rec+hsoff::kRecStart);
  p.target=vec(s.rec+hsoff::kRecTarget);
  s.hook=linked_actor(env,s.rec+rec_off::kHookLink);
  if (!s.hook) return p;
  p.hook_pos=vec(s.hook+off::kActorPos);
  const uptr c=env.follow(s.hook,{off::kActorComponents,comp_off::kSlot}).value_or(0);
  if (mapped(env,c,comp_off::kSize,false) && env.read_ptr(c+comp_off::kOwner)==s.hook &&
      env.read_or<u32>(c+comp_off::kType)==comp_off::kExpectedType && vtable_off(env,c)) {
    s.component=c;
    s.component_state=env.read_opt<u32>(c+comp_off::kActiveStateIdx);
    const uptr cached=c+comp_off::kCachedRecord;
    s.cached_flags=env.read_opt<u8>(cached+rec_off::kFlags);
    s.cached_ready=env.read_opt<u8>(cached+hsoff::kRecReady);
    p.cached_target=vec(cached+hsoff::kRecTarget);
  }
  s.bullet=find_bullet(env,s.hook,s.body,false);
  if (!s.bullet) return p;
  // Contact-set identity is diagnostic only. Do not traverse it.
  s.contact_set=env.read_ptr(s.bullet+bullet_off::kContactsPtr);
  s.enabled=env.read_opt<u32>(s.bullet+bullet_off::kEnabledFlags);
  s.mode=env.read_opt<u32>(s.bullet+bullet_off::kMode);
  p.bullet_pos=vec(s.bullet+bullet_off::kCurrMotion);
  const auto pose=env.read_opt<HookshotBulletPose>(s.bullet+bullet_off::kCurrMotion);
  if (pose && vec_finite(pose->vel)) {
    p.velocity=pose->vel;
    s.zero_velocity=is_zero(pose->vel);
  }
  p.body_flags=env.read_opt<u64>(s.body+bullet_off::kBodyFlags);
  const uptr pending=env.read_ptr(s.body+bullet_off::kBodyPendingPtr);
  if (mapped(env,pending,bullet_off::kPendingSize,false)) {
    p.pending_mask=env.read_opt<u64>(pending+bullet_off::kPendingMask);
    p.pending_value=env.read_opt<u32>(pending+bullet_off::kPendingValue);
  }
  // Prefer a queued suppression update, as read_hookshot_storage does.
  // Preserve unreadable fields as unknown rather than falsely saying off.
  if (p.pending_mask && (*p.pending_mask & bullet_off::kPendingSuppressedBit)) {
    if (p.pending_value) s.suppressed=(*p.pending_value&1u)!=0;
  } else if (p.body_flags) {
    s.suppressed=(*p.body_flags&bullet_off::kBodySuppressedBit)!=0;
  }
  return p;
}

namespace {

std::optional<HookshotAimQuery> read_aim_query(const GameEnv& env, uptr q) noexcept {
  if (!env || !env.build->hs_vt_hitcheck ||
      !mapped(env, q, query_off::kSize, false) || !env.has_vtable(q, *env.build->hs_vt_hitcheck))
    return std::nullopt;
  const auto status = env.read_opt<u16>(q + query_off::kStatus);
  const auto origin = env.read_opt<Vec3>(q + query_off::kOrigin);
  const auto dir = env.read_opt<Vec3>(q + query_off::kDirection);
  const auto result = env.read_opt<std::array<u8, query_off::kResultSize>>(q + query_off::kResult);
  if (!status || !origin || !dir || !result ||
      !origin->bounded(kPlausibleCoord) || !dir->bounded(kPlausibleCoord))
    return std::nullopt;
  return HookshotAimQuery{*status, *origin, *dir, *result};
}

std::optional<Vec3> aim_vec(const GameEnv& env, uptr addr) noexcept {
  const auto v = env.read_opt<Vec3>(addr);
  return v && v->bounded(kPlausibleCoord) ? v : std::nullopt;
}

void trace_vec(const char* name, std::optional<Vec3> p) noexcept {
  if (p)
    platform::log_printf("HSS aim: %s %.4f %.4f %.4f", name, double(p->x), double(p->y), double(p->z));
  else
    platform::log_printf("HSS aim: %s unavailable", name);
}

void trace_query(const HookshotAimQuery& q) noexcept {
  const u32 body = load_le<u32>(q.result.data() + query_off::kResultBodyId - query_off::kResult);
  platform::log_printf("HSS aim: query status=%u body=%08x", unsigned(q.status), unsigned(body));
  trace_vec("query origin", q.origin);
  trace_vec("query direction", q.direction);
  // Raw result, since only the body ID is documented.
  for (usize i = 0; i + 16 <= q.result.size(); i += 16)
    platform::log_printf("HSS aim: query +%02x %08x %08x %08x %08x", unsigned(query_off::kResult + i),
                       unsigned(load_le<u32>(q.result.data() + i)),
                       unsigned(load_le<u32>(q.result.data() + i + 4)),
                       unsigned(load_le<u32>(q.result.data() + i + 8)),
                       unsigned(load_le<u32>(q.result.data() + i + 12)));
  platform::log_printf("HSS aim: query +D8 %04x", unsigned(load_le<u16>(q.result.data() + 0x30)));
}

}  // namespace

std::optional<Vec3> estimate_hookshot_storage_point(Vec3 feet, const CameraPose& c,
                                                   const std::array<f32, 12>& weapon_l,
                                                   const std::array<f32, 12>* weapon_r, bool refine_pose) noexcept {
  if (!feet.bounded(kPlausibleCoord))
    return std::nullopt;
  for (usize i = 0; i < 3; ++i) {
    if (!(c.eye[i] > -kPlausibleCoord && c.eye[i] < kPlausibleCoord &&
          c.at[i] > -kPlausibleCoord && c.at[i] < kPlausibleCoord))
      return std::nullopt;
  }
  const Vec3 aim{static_cast<f32>(c.at[0] - c.eye[0]), static_cast<f32>(c.at[1] - c.eye[1]),
                 static_cast<f32>(c.at[2] - c.eye[2])};
  const f32 horizontal = aim.length_xz(), len = aim.length();
  const Vec3 bone{weapon_l[3], weapon_l[7], weapon_l[11]};
  if (!(horizontal > 0.001f && len > 0.001f) ||
      !bone.bounded(kPlausibleCoord) || (bone - feet).len_sq() > 9.0f)
    return std::nullopt;
  const Vec3 forward{aim.x / horizontal, 0.0f, aim.z / horizontal};
  const Vec3 right{-forward.z, 0.0f, forward.x};
  const f32 sin_pitch = aim.y / len, cos_pitch = horizontal / len;
  const Vec3 pose = bone - feet;
  const f32 side = pose.dot(right);
  const f32 ahead = pose.dot(forward);
  // Fit local forward/right/up offsets from the 41 completed
  // captures in the two preceding wall logs (09:15:46 and 09:32:25).
  // Include the idle bone's local forward position and height, in addition
  // to pitch and lateral position. No surface or world-coordinate lookup.
  const Vec3 revised = Vec3{-0.0039462325f, -0.0292667418f, 0.3836501360f}
      + Vec3{-0.0027307740f, 0.0620810725f, 0.2499911316f} * sin_pitch
      + Vec3{0.1226149706f, -0.0189314532f, 0.2783540182f} * cos_pitch
      + Vec3{-0.9506058478f, -0.9134751009f, 0.2534089344f} * side
      + Vec3{-0.1235936360f, 0.0703064225f, -0.3459098345f} * ahead
      + Vec3{-0.0110147581f, -0.0688893154f, -0.4758634056f} * pose.y;
  // The revised fit has no nearly vertical upward shots in its training
  // data (max sin_pitch ~0.778). Preserve the original steep-up solution
  // instead of extrapolating it by ~17 cm; blend outside the training range
  // to avoid a jump as the player raises the aim.
  const Vec3 steep_up = Vec3{-0.03663036f, -0.10025300f, -0.01970119f}
      + Vec3{0.02542695f, 0.02051338f, 0.09137576f} * sin_pitch
      + Vec3{0.08398913f, -0.01024998f, -0.04806549f} * cos_pitch
      + Vec3{-0.84801032f, -1.25838802f, 0.02303685f} * side;
  const f32 blend = std::clamp((sin_pitch - 0.80f) / 0.15f, 0.0f, 1.0f);
  Vec3 offset = revised * (1.0f - blend) + steep_up * blend;
  // Fit residuals against the preceding estimator on 213 earlier
  // paired release/stored samples (one inconsistent capture excluded).
  // The 21 new samples in log2(1).txt were held out. Correction uses
  // both idle weapon translations, never a surface or world identity.
  // A 4 cm cap limits extrapolation; taper away before steep-up aim.
  if (weapon_r && sin_pitch < 0.80f) {
    const Vec3 rb{(*weapon_r)[3],(*weapon_r)[7],(*weapon_r)[11]};
    if (rb.bounded(kPlausibleCoord) && (rb-feet).len_sq() <= 9.0f) {
      const Vec3 rp=rb-feet;
      Vec3 correction=Vec3{-0.2786308202f,-0.1840731288f,-0.1323643375f}
          + Vec3{0.0535113745f,0.0843680331f,0.0208414161f}*sin_pitch
          + Vec3{0.1432892735f,0.0276156981f,0.1077161832f}*cos_pitch
          + Vec3{0.4125703719f,0.0494792583f,-0.1982098492f}*side
          + Vec3{-0.0479998022f,0.1206712424f,0.0605472412f}*ahead
          + Vec3{-0.1470806690f,-0.1633231884f,-0.1532094824f}*pose.y
          + Vec3{-0.2914521602f,-0.1098909865f,-0.2360076314f}*rp.dot(forward)
          + Vec3{0.9508251243f,0.4549868750f,-0.3219147625f}*rp.dot(right)
          + Vec3{0.1433648730f,0.2130914101f,0.3884504071f}*rp.y;
      const f32 n=correction.length();
      if (n>0.04f) correction=correction*(0.04f/n);
      offset+=correction*std::clamp((0.80f-sin_pitch)/0.15f,0.0f,1.0f);
    }
  }
  // Optional release-pose residual includes steep aim; the original
  // estimate is retained outside the measured pose range.
  if (refine_pose && weapon_r) {
    const Vec3 rb{(*weapon_r)[3],(*weapon_r)[7],(*weapon_r)[11]};
    if (rb.bounded(kPlausibleCoord) && (rb-feet).len_sq()<=9.0f) {
      const Vec3 rp=rb-feet;
      offset+=hss_release_pose_refinement({sin_pitch,cos_pitch,side,ahead,pose.y,
          rp.dot(forward),rp.dot(right),rp.y});
    }
  }
  const Vec3 p = bone + forward * offset.x + right * offset.y + Vec3{0.0f, offset.z, 0.0f};
  return p.bounded(kPlausibleCoord) ? std::optional<Vec3>(p) : std::nullopt;
}

bool hookshot_aiming(const LinkState& s,u32 game_buttons) noexcept {
  return s.hand==5 && s.zr==5 && s.weapon==6 && (s.action==40 || s.action==65) &&
      (game_buttons & platform::btn::ZR) && !(game_buttons & platform::btn::B);
}

std::optional<HookshotBodyCapsule> hookshot_stationary_capsule(Vec3 center,HssCapsuleGeometry g,
                                                              bool stored) noexcept {
  if (!center.bounded(kMaxWorldCoord) || !(g.radius>0.025f && g.radius<0.20f) ||
      !(g.length>0.05f && g.length<0.40f)) return std::nullopt;
  return HookshotBodyCapsule{center,center+Vec3{0,0,g.length},g.radius,stored};
}

std::optional<HookshotBodyCapsule> hookshot_pose_capsule(const HookshotBulletPose& pose,
    HssCapsuleGeometry g,bool stored) noexcept {
  auto c=hookshot_stationary_capsule(pose.pos,g,stored);
  if (!c) return std::nullopt;
  const auto& m=pose.rot;
  const Vec3 x{m[0],m[3],m[6]},y{m[1],m[4],m[7]},z{m[2],m[5],m[8]};
  const auto near=[](f32 v,f32 target) noexcept {
    return v>=target-0.01f && v<=target+0.01f;
  };
  if (!near(x.len_sq(),1) || !near(y.len_sq(),1) || !near(z.len_sq(),1) ||
      !near(x.dot(y),0) || !near(x.dot(z),0) || !near(y.dot(z),0) ||
      !near(x.cross(y).dot(z),1)) return std::nullopt;
  c->b=pose.pos+z*g.length;
  return c;
}

std::optional<HookshotBodyCapsule> read_hookshot_body(const GameEnv& env,u32 key,
    const HookshotStorageContinuity* continuity) noexcept {
  if (!env || env.build->revision!=65536 || !env.build->hs_vt_bullet) return std::nullopt;
  const uptr rec=hookshot_weapon_record(env,key);
  if (!rec) return std::nullopt;
  const auto active=env.read_opt<u8>(rec+hsoff::kRecActive);
  if (!active) return std::nullopt;
  const uptr hook=linked_actor(env,rec+rec_off::kHookLink);
  if (!hook) return std::nullopt;
  const auto name=env.read_cstr<32>(env.read_ptr(hook+off::kActorName));
  if (!name || name->view()!="Shootable_Hook") return std::nullopt;
  uptr body=0;
  const uptr bullet=find_bullet(env,hook,body,false);
  if (!bullet) return std::nullopt;
  const auto enabled=env.read_opt<u32>(bullet+bullet_off::kEnabledFlags);
  const auto mode=env.read_opt<u32>(bullet+bullet_off::kMode);
  if (!enabled || !(*enabled&1u) || mode!=kBulletModeHook) return std::nullopt;
  const auto pose=env.read_opt<HookshotBulletPose>(bullet+bullet_off::kCurrMotion);
  if (!pose || !pose->pos.bounded(kMaxWorldCoord)) return std::nullopt;
  const auto g=read_native_hookshot_capsule(env,bullet);
  if (!g) return std::nullopt;
  if (!*active) {
    // Only a genuinely held storage has an idle but still enabled controller.
    const auto storage=read_hookshot_storage(env,rec,false,false,continuity);
    if (storage.state!=HookshotStorage::Held || !storage.pos) return std::nullopt;
    // Reject inconsistent snapshots instead of drawing an old point.
    if (dist_sq(*storage.pos,pose->pos)>0.001f*0.001f) return std::nullopt;
    return hookshot_pose_capsule(*pose,*g,true);
  }
  return hookshot_pose_capsule(*pose,*g);
}

std::optional<HookshotAimSample> read_hookshot_aim(const GameEnv& env, u32 key, bool include_diagnostics) noexcept {
  if (!env || !env.build->hs_vt_hitcheck || !env.build->hs_vt_bullet)
    return std::nullopt;
  const uptr rec = hookshot_weapon_record(env, key);
  if (!rec)
    return std::nullopt;
  const auto flags = env.read_opt<std::array<u8, hsoff::kRecReady - hsoff::kRecActive + 1>>(
      rec + hsoff::kRecActive);
  const auto words = include_diagnostics ? env.read_opt<std::array<u32, 24>>(rec + 0x58) : std::nullopt;
  const auto start = env.read_opt<Vec3>(rec + hsoff::kRecStart);
  const auto target = env.read_opt<Vec3>(rec + hsoff::kRecTarget);
  const auto dir = env.read_opt<Vec3>(rec + rec_off::kDir);
  if (!flags || !start || !target || !dir)
    return std::nullopt;
  const bool pose_valid=start->bounded(kPlausibleCoord) && target->bounded(kPlausibleCoord) &&
                        dir->bounded(kPlausibleCoord);
  // A newly allocated idle record can contain unset shot coordinates.
  // These are diagnostic, not inputs to the release-point estimator.
  if (!pose_valid && (*flags)[0]) return std::nullopt;

  HookshotAimSample s{.rec = rec, .key = key, .active = (*flags)[0],
                       .state = (*flags)[hsoff::kRecState - hsoff::kRecActive],
                       .ready = (*flags)[hsoff::kRecReady - hsoff::kRecActive],
                       .flags = (*flags)[rec_off::kFlags - hsoff::kRecActive],
                       .start = pose_valid?*start:Vec3{}, .target = pose_valid?*target:Vec3{},
                       .direction = pose_valid?*dir:Vec3{}, .record_pose_valid=pose_valid,
                       .record_words = words};
  const uptr hook = linked_actor(env, rec + rec_off::kHookLink);
  if (!hook)
    return s;
  const auto name = env.read_cstr<32>(env.read_ptr(hook + off::kActorName));
  if (!name || name->view() != "Shootable_Hook")
    return s;
  if (include_diagnostics) {
    s.hook_pos = aim_vec(env, hook + off::kActorPos);
    const uptr c = env.follow(hook, {off::kActorComponents, comp_off::kSlot}).value_or(0);
    if (mapped(env, c, comp_off::kSize, false) && env.read_ptr(c + comp_off::kOwner) == hook &&
        env.read_or<u32>(c + comp_off::kType) == comp_off::kExpectedType && vtable_off(env, c)) {
      s.cached_target = aim_vec(env, c + comp_off::kCachedRecord + hsoff::kRecTarget);
      s.cached_direction = aim_vec(env, c + comp_off::kCachedRecord + rec_off::kDir);
    }
    s.query = read_aim_query(env, find_hitcheck(env, hook, false));
  }
  uptr body = 0;
  const uptr bullet = find_bullet(env, hook, body, false);
  if (bullet) {
    s.capsule = read_native_hookshot_capsule(env, bullet);
    const uptr set = env.read_ptr(bullet + bullet_off::kContactsPtr);
    if (mapped(env, set, bullet_off::kContactsSize, false)) {
      s.native_contact_set = set;
      s.native_bullet = bullet;
      s.native_body = body;
      s.native_actor = hook;
    }
    // The ready byte may stay clear after a climb or a fall. Read the
    // live controller's enable/mode in that case even without logging.
    if (include_diagnostics || !s.ready) {
      s.bullet_enabled = env.read_opt<u32>(bullet + bullet_off::kEnabledFlags);
      s.bullet_mode = env.read_opt<u32>(bullet + bullet_off::kMode);
    }
    if (include_diagnostics) {
      s.bullet_pos = aim_vec(env, bullet + bullet_off::kCurrMotion);
      // Disabled controllers may retain a previous contact list. Don't treat it as live.
      if (s.bullet_enabled && (*s.bullet_enabled & 1u) && s.bullet_mode == kBulletModeHook)
        s.bullet_contact = bullet_contact(env, bullet, s.bullet_hookable);
    }
  }
  return s;
}

bool hookshot_aim_ready(const HookshotAimSample& s) noexcept {
  if (s.active || s.state) return false;
  if (s.ready == 1) return true;
  // The alternate path requires a validated, disabled Hookshot controller,
  // not just an idle record. A missing read or enabled Bullet fails closed.
  // Callers must still establish no held/carried HSS and an eligible aim pose.
  return s.ready == 0 && s.key == kHookshotKey && s.rec && s.capsule &&
      s.native_actor && s.native_body && s.native_bullet && s.native_contact_set &&
      s.bullet_enabled && !(*s.bullet_enabled & 1u) &&
      s.bullet_mode && *s.bullet_mode == kBulletModeHook;
}

void trace_hookshot_aim(const HookshotAimSample& s) noexcept {
  platform::log_printf("HSS aim: key=%08x active=%u state=%u ready=%u flags=%02x",
                       unsigned(s.key), unsigned(s.active), unsigned(s.state), unsigned(s.ready), unsigned(s.flags));
  trace_vec("record start", s.record_pose_valid?std::optional<Vec3>(s.start):std::nullopt);
  trace_vec("record target", s.record_pose_valid?std::optional<Vec3>(s.target):std::nullopt);
  trace_vec("record dir", s.record_pose_valid?std::optional<Vec3>(s.direction):std::nullopt);
  if (s.record_words) {
    const auto& words = *s.record_words;
    for (usize i = 0; i < words.size(); i += 4)
      platform::log_printf("HSS aim: record +%02x %08x %08x %08x %08x", unsigned(0x58 + 4*i),
                           unsigned(words[i]), unsigned(words[i+1]),
                           unsigned(words[i+2]), unsigned(words[i+3]));
  } else {
    platform::log_printf("HSS aim: record dump unavailable");
  }
  trace_vec("cached target", s.cached_target);
  trace_vec("cached dir", s.cached_direction);
  trace_vec("hook actor", s.hook_pos);
  trace_vec("bullet pos", s.bullet_pos);
  platform::log_printf("HSS aim: bullet enabled=%d mode=%d contact=%d hookable=%d",
                       s.bullet_enabled ? int(*s.bullet_enabled & 1u) : -1,
                       s.bullet_mode ? int(*s.bullet_mode) : -1,
                       s.bullet_contact ? int(*s.bullet_contact) : -1,
                       s.bullet_hookable ? int(*s.bullet_hookable) : -1);
  if (s.query)
    trace_query(*s.query);
  else
    platform::log_printf("HSS aim: hook query unavailable");
}

void trace_link_aim_queries(const GameEnv& env, bool inventory) noexcept {
  if (!env || !env.build->hs_vt_hitcheck)
    return;
  const uptr link = link_actor();
  const uptr table = link ? env.follow(link, {off::kActorComponents, query_off::kTableSlot}).value_or(0) : 0;
  const auto count = table ? env.read_opt<u32>(table + query_off::kTableCount) : std::nullopt;
  const uptr rows = table ? env.read_ptr(table + query_off::kTableRows) : 0;
  if (!count || *count > query_off::kMaxRows || !mapped(env, rows, *count * query_off::kRowStride, false)) {
    if (inventory)
      platform::log_printf("HSS aim: Link query table unavailable");
    return;
  }
  if (inventory)
    platform::log_printf("HSS aim: Link query table count=%u", unsigned(*count));
  // Limit detailed logging even if Link has many matching queries. Inventory
  // keys/vtables only, never interpret a different query class as HitCheck.
  unsigned detailed = 0;
  for (u32 i = 0; i < *count; ++i) {
    const uptr row = rows + i * query_off::kRowStride;
    const auto key = env.read_opt<u32>(row);
    const uptr q = env.read_ptr(row + query_off::kRowQueryPtr);
    const u32 vt = vtable_off(env, q);
    if (inventory && i < 64 && key)
      platform::log_printf("HSS aim: Link query key=%08x vt=%08x", unsigned(*key), unsigned(vt));
    if (key && vt == *env.build->hs_vt_hitcheck && detailed < 4) {
      if (const auto sample = read_aim_query(env, q)) {
        platform::log_printf("HSS aim: Link HitCheck key=%08x", unsigned(*key));
        trace_query(*sample);
        ++detailed;
      }
    }
  }
}

bool hookshot_apply_supported(const GameEnv& env) noexcept {
  if (!env.valid())
    return false;
  const auto& b = *env.build;
  return b.hs_actor_link_bind && b.hs_vt_hitcheck && b.hs_vt_bullet && b.hs_bullet_enable &&
         b.hs_bullet_disable && b.hs_bullet_set_pos && b.hs_bullet_set_rot &&
         b.hs_bullet_set_vel && b.hs_bullet_set_ang_vel;
}

std::optional<HookshotHandle> resolve_hookshot(const GameEnv& env, u32 key) noexcept {
  if (!env.valid())
    return std::nullopt;
  HookshotHandle h{};
  h.link = link_actor();
  h.bucket = find_bucket(env, h.link, key);
  h.rec = bucket_record(env, h.bucket, true);
  if (!h.rec)
    return std::nullopt;
  h.key = key;
  h.shot_active = env.read_or<u8>(h.rec + hsoff::kRecActive) != 0;
  h.hook = linked_actor(env, h.rec + rec_off::kHookLink);
  if (h.hook) {
    const auto name = env.read_cstr<32>(env.read_ptr(h.hook + off::kActorName));
    if (!name || name->view() != "Shootable_Hook")
      return std::nullopt;
    h.comp = find_component(env, h.hook, h.states);
    if (!h.comp)
      return std::nullopt;
    h.bullet = find_bullet(env, h.hook, h.body);
    h.query = find_hitcheck(env, h.hook);
  }
  return h;
}

std::optional<HookshotRecordSnapshot> capture_hookshot(const GameEnv& env, const HookshotHandle& h) noexcept {
  HookshotRecordSnapshot r{};
  r.version = kHookshotSnapshotVersion;
  r.key = h.key;

  if (!read_bytes_ok(env, h.bucket + bucket_off::kTail, r.bucket) ||
      !read_slices(env, h.rec, r.record, kRecordSlices) ||
      !read_cstr_into(env, env.read_ptr(h.rec + rec_off::kBone), r.bone) ||
      !capture_ref(env, h.rec + rec_off::kAttachLink, h.link, h.hook, r.attachment)) {
    return std::nullopt;
  }

  if (!h.hook) {
    if (env.read_or<u32>(h.rec + rec_off::kHookLink + link_off::kRuntimeId) != link_off::kEmptyId)
      return std::nullopt;
    return r;
  }

  r.have_hook = true;
  if (!capture_bullet(env, h, r.bullet) ||
      !capture_query(env, h.query, r.query) ||
      !capture_component(env, h, r.component, r.hit)) {
    return std::nullopt;
  }
  if (!snapshot_valid(env, r))
    return std::nullopt;
  return r;
}

Result<void, HookshotError> apply_hookshot(const GameEnv& env, const HookshotHandle& h,
                                           const HookshotRecordSnapshot& snap,
                                           bool allow_session_refs) noexcept {
  if (!hookshot_apply_supported(env))
    return Err(HookshotError::Unsupported);
  if (!snapshot_valid(env, snap))
    return Err(HookshotError::InvalidSnapshot);

  GZ_TRY_VOID(preflight_targets(env, h, snap));
  GZ_TRY(refs, resolve_all_refs(env, h, snap, allow_session_refs));

  if (!bind_actor_link(env, h.rec + rec_off::kAttachLink, refs.attachment, snap.attachment.flags))
    return Err(HookshotError::BindFailed);

  const usize bslot = (snap.key == kLongshotKey) ? 0u : 1u;
  if (snap.have_hook)
    GZ_TRY_VOID(commit_hook_state(env, h, snap, refs, bslot));

  if (!commit_record_state(env, h, snap, bslot))
    return Err(HookshotError::NoRecord);

  if (snap.have_hook && snap.bullet.vtable && !restore_bullet(env, h.bullet, h.body, snap.bullet))
    return Err(HookshotError::BulletFailed);
  return {};
}

namespace {

// The preferred live Shootable_Hook record (longshot first if owned, else hookshot first).
std::optional<HookshotHandle> resolve_preferred_hookshot(const GameEnv& env) noexcept {
  const bool has_longshot = pouch_stock("Item_Longshot") > 0;
  const std::array<u32, 2> order = has_longshot ? std::array<u32, 2>{kLongshotKey, kHookshotKey}
                                                : std::array<u32, 2>{kHookshotKey, kLongshotKey};
  for (u32 key : order) {
    if (auto h = resolve_hookshot(env, key); h && h->hook)
      return h;
  }
  return std::nullopt;
}

// Turns a captured snapshot into a stored idle (state 0) HSS state at world position `pos`.
void make_synthetic_hookshot(HookshotRecordSnapshot& snap, Vec3 pos, Vec3 link_pos) noexcept {
  auto& comp = snap.component;
  comp.pos = pos;
  comp.rot = kIdentity3x3;

  put_at<bucket_off::kTailField>(snap.bucket, 0u);

  Vec3 dir = pos - link_pos;
  const f32 len_sq = dir.len_sq();
  dir = (len_sq > 1e-6f) ? dir * (0.25f / fast_sqrtf(len_sq)) : Vec3{0.0f, 0.0f, 0.25f};

  put_at<rec_off::kMode>(snap.record, 2u);
  put_at<rec_off::kDir>(snap.record, dir);
  put_at<hsoff::kRecStart>(snap.record, link_pos);
  put_at<hsoff::kRecTarget>(snap.record, pos);
  put_at<rec_off::kPhase>(snap.record, 2u);
  put_at<rec_off::kFlagCC>(snap.record, 1u);
  put_at<rec_off::kFlagD0>(snap.record, 1u);
  put_at<rec_off::kFlagD4>(snap.record, 1u);
  snap.record[hsoff::kRecActive] = 0u;
  snap.record[rec_off::kFlags] = 0x6Au;
  snap.record[rec_off::kFlagDA] = 1u;
  snap.record[hsoff::kRecState] = 0u;
  snap.record[rec_off::kRequest] = 0u;
  snap.record[hsoff::kRecReady] = 0u;
  snap.record[rec_off::kFlagF4] = 0x07u;

  std::copy_n(snap.record.begin() + rec_off::kScalarBlock, rec_off::kScalarBlockLen,
              comp.cached_record.begin() + rec_off::kScalarBlock);
  comp.cached_record[rec_off::kFlags] = 0x2Au;
  comp.cached_record[rec_off::kFlagDA] = 0u;
  comp.cached_record[hsoff::kRecReady] = 1u;
  comp.cached_bone = snap.bone;
  comp.cached_hook.kind = HookshotRefKind::Hook;
  comp.cached_attachment = snap.attachment;

  comp.flags = {.mode = 3u, .current_state = 0u, .flag = 1u};
  comp.tail[0] = 0x0Eu;
  comp.tail[2] = 0x01u;

  put_at<state_off::kIdleTimer>(comp.states[0].data, 1.0f);
  comp.states[0].data[state_off::kIdleFlag] = 0u;
  put_at<state_off::kReadyTimer>(comp.states[1].data, 1.0f);
  snap.hit = HookshotActorRef{};

  snap.query.origin = pos;
  snap.query.direction = {0.0f, 0.0f, 1.0f};

  snap.bullet.enabled = true;
  snap.bullet.body_suppressed = true;
  const HookshotBulletPose idle{.pos = pos, .rot = comp.rot};
  snap.bullet.motion = {idle, idle};

  snap.tracked_storage = true;
}

}  // namespace

Result<u32, HookshotError> set_hookshot_storage_at(const GameEnv& env, Vec3 pos,
                                                std::optional<u32> load_weapon) noexcept {
  if (!hookshot_apply_supported(env))
    return Err(HookshotError::Unsupported);
  if (load_weapon && *load_weapon != kHookshotKey && *load_weapon != kLongshotKey)
    return Err(HookshotError::NoRecord);
  const auto h = load_weapon ? resolve_hookshot(env, *load_weapon) : resolve_preferred_hookshot(env);
  if (!h)
    return Err(link_actor() ? HookshotError::NoRecord : HookshotError::NoLink);
  if (h->shot_active)
    return Err(HookshotError::ActiveShot);
  if (!h->hook)
    return Err(HookshotError::InvalidHook);
  if (!h->bullet || !h->body)
    return Err(HookshotError::InvalidBullet);

  auto snap = capture_hookshot(env, *h);
  if (!snap)
    return Err(HookshotError::InvalidComponent);

  const Vec3 link_pos = env.read_or<Vec3>(h->link + off::kActorPos, pos);
  if (load_weapon) {
    if (!pos.bounded(kMaxWorldCoord) || !link_pos.bounded(kMaxWorldCoord))
      return Err(HookshotError::InvalidSnapshot);
    // The shot may have pulled Link to an actor. Do not carry that actor over to
    // the stored coordinates. make_synthetic_hookshot mirrors this into the cache.
    if (snap->attachment.kind == HookshotRefKind::Banc || snap->attachment.kind == HookshotRefKind::Session)
      snap->attachment = {};
  }
  make_synthetic_hookshot(*snap, pos, link_pos);
  if (h->query && snap->query.empty_vtable == 0)
    snap->query.empty_vtable = vtable_off(env, h->query);

  GZ_TRY_VOID(apply_hookshot(env, *h, *snap, true));

  platform::log_printf("hs storage: set %08x at %.2f, %.2f, %.2f", h->key, pos.x, pos.y, pos.z);
  return h->key;
}

std::optional<HookshotStorage> refresh_paused_hookshot_contacts(const GameEnv& env, u32 key,
                                                               Vec3 pos) noexcept {
  // The synchronous 1.0.0 Bullet manager loop acquires its light semaphore
  // at +0x80, calls this update for each registered Bullet, then releases it.
  constexpr u32 kBulletUpdate = 0x386C380;
  constexpr u32 kAcquireSemaphore = 0x3BE4C30;
  constexpr u32 kReleaseSemaphore = 0x3BE4C40;
  constexpr u32 kContactReceiver = 0x130;
  constexpr u32 kRootContactReceiver = 0x678;
  constexpr u32 kContactReceiverVtable = 0x4BCB998;
  static const char* last_rejection = nullptr;
  const auto reject = [&](const char* reason) noexcept -> std::optional<HookshotStorage> {
    if (last_rejection != reason)
      platform::log_printf("HSS item wheel contact: %s", reason);
    last_rejection = reason;
    return std::nullopt;
  };

  if (!env || env.build->revision != 65536 ||
      env.read_opt<u64>(env.main_base + kBulletUpdate) != 0xD10503FFD503237Full ||
      env.read_opt<u32>(env.main_base + 0x386C514u) != 0x940584CFu ||
      env.read_opt<u64>(env.main_base + 0x3857568u) != 0x940E35B191020000ull ||
      env.read_opt<u64>(env.main_base + kAcquireSemaphore) != 0xF9423611D00083B0ull ||
      env.read_opt<u64>(env.main_base + kReleaseSemaphore) != 0xF9423A11D00083B0ull ||
      env.read_opt<u64>(env.main_base + 0x386CEC0u) != 0xD65F03C0F9409800ull)
    return reject("native update unavailable");

  const auto gd = active_gamedata();
  if (!gd || !gd->game_paused() || gd->game_menu_screen() ||
      gd->get_bool(field::kIsLoadingBanc.hash).value_or(false) ||
      gd->get_bool(murmur3("System_IsSaveLoading")).value_or(false) || !current_scene(env))
    return reject("item wheel state unavailable");

  const auto manager = env.follow_main(env.build->phive_mgr_ptr, {0, 0, 0xC0u, 0x138u});
  const auto world = phive_world_ptr(0);
  const auto world_vt = env.read_ptr(world);
  if (!manager || !mapped(env, *manager, 0xA8, true) ||
      !world_vt || env.read_ptr(world_vt + 0x410u) != env.main_base + 0x1890C6Cu)
    return reject("physics world unavailable");

  const uptr semaphore = *manager + 0x80;
  call_game<void(uptr)>(env.main_base, kAcquireSemaphore, semaphore);
  struct ReleaseSemaphore {
    uptr base;
    uptr semaphore;
    ~ReleaseSemaphore() { call_game<void(uptr, i32)>(base, kReleaseSemaphore, semaphore, 1); }
  } release{env.main_base, semaphore};

  const auto h = resolve_hookshot(env, key);
  if (!h || h->shot_active || !h->bullet)
    return reject("idle Bullet unavailable");
  const uptr bullet = h->bullet;
  const auto flags = env.read_opt<u32>(bullet + bullet_off::kEnabledFlags);
  constexpr u32 kSkipCollision = 1u << 3;
  if (!flags || (*flags & (kSkipCollision | 1u)) != 1u ||
      env.read_opt<uptr>(bullet + 0x118u) != bullet ||
      env.read_opt<uptr>(bullet + 0x120u) != *manager + 0x10u)
    return reject("Bullet unavailable in the physics manager");

  // Hookshot and Longshot use a receiver embedded in their own physics root.
  // The native update can copy selected contacts to that receiver.
  const auto receiver = env.read_opt<uptr>(bullet + kContactReceiver);
  const uptr root = bullet_physics_root(env, h->hook);
  if (!receiver || (*receiver && (!root || *receiver != root + kRootContactReceiver ||
                                 !mapped(env, *receiver, 0x98, true) ||
                                 !env.has_vtable(*receiver, kContactReceiverVtable))) ||
      env.read_opt<uptr>(bullet + 0x100u) != uptr{0})
    return reject("Bullet contact receiver unavailable");

  const auto body = read_hookshot_body(env, key);
  if (!body || !body->stored || dist_sq(body->a, pos) != 0.0f)
    return reject("stored capsule did not match the edited point");
  const auto pose = env.read_opt<HookshotBulletPose>(bullet + bullet_off::kCurrMotion);
  const uptr set = env.read_ptr(bullet + bullet_off::kContactsPtr);
  const auto slots = env.read_opt<u32>(set + 0x10u);
  if (!pose || !is_zero(pose->ang_vel) ||
      env.read_opt<u32>(set + contact_off::kMode) != 1u ||
      !slots || *slots > contact_off::kMaxEntries ||
      (*slots && !mapped(env, env.read_ptr(set + 0x18u), *slots * sizeof(uptr), true)))
    return reject("Bullet contact set unavailable");

  call_game<void(uptr)>(env.main_base, kBulletUpdate, bullet);
  const auto updated = read_hookshot_storage(env, h->rec, true);
  if (!updated.pos || updated.bullet_identity != bullet || dist_sq(*updated.pos, pos) != 0.0f)
    return reject("refreshed Bullet did not match the edited point");
  last_rejection = nullptr;
  return updated;
}

}  // namespace gz::game
