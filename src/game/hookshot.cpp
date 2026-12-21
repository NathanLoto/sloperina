#include "game/hookshot.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <type_traits>

#include "core/binary.hpp"
#include "core/string.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/pouch.hpp"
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

uptr find_hitcheck(const GameEnv& env, uptr hook) noexcept {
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
  return mapped(env, q, query_off::kSize, true) && env.has_vtable(q, *env.build->hs_vt_hitcheck) ? q : 0;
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

uptr find_bullet(const GameEnv& env, uptr hook, uptr& out_body) noexcept {
  out_body = 0;
  if (!env.valid() || !env.build->hs_vt_bullet)
    return 0;
  const uptr root =
      env.follow(hook, {off::kActorComponents, bullet_off::kPhysCompSlot, bullet_off::kRootOffset}).value_or(0);
  const uptr table = root ? env.read_ptr(root + bullet_off::kTablePtr) : 0;
  const uptr row = table ? find_row(env, env.read_ptr(table + bullet_off::kTableRows),
                                    env.read_or<u32>(table + bullet_off::kTableCount), bullet_off::kMaxRows,
                                    bullet_off::kRowStride, bullet_off::kRowKey, kBulletKey)
                         : 0;
  if (!row)
    return 0;
  const uptr bullet = env.read_ptr(row);
  const uptr body = env.read_ptr(root + bullet_off::kBodyPtr);
  const uptr contacts = bullet ? env.read_ptr(bullet + bullet_off::kContactsPtr) : 0;
  if (!mapped(env, bullet, bullet_off::kBulletSize, true) ||
      !env.has_vtable(bullet, *env.build->hs_vt_bullet) ||
      !mapped(env, body, bullet_off::kBodySize, true) || !vtable_off(env, body) ||
      !mapped(env, contacts, bullet_off::kContactsSize, true)) {
    return 0;
  }
  out_body = body;
  return bullet;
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

Result<u32, HookshotError> set_hookshot_storage_at(const GameEnv& env, Vec3 pos) noexcept {
  if (!hookshot_apply_supported(env))
    return Err(HookshotError::Unsupported);
  const auto h = resolve_preferred_hookshot(env);
  if (!h)
    return Err(link_actor() ? HookshotError::NoRecord : HookshotError::NoLink);
  if (h->shot_active)
    return Err(HookshotError::ActiveShot);
  if (!h->bullet || !h->body)
    return Err(HookshotError::InvalidBullet);

  auto snap = capture_hookshot(env, *h);
  if (!snap)
    return Err(HookshotError::InvalidComponent);

  const Vec3 link_pos = env.read_or<Vec3>(h->link + off::kActorPos, pos);
  make_synthetic_hookshot(*snap, pos, link_pos);
  if (h->query && snap->query.empty_vtable == 0)
    snap->query.empty_vtable = vtable_off(env, h->query);

  GZ_TRY_VOID(apply_hookshot(env, *h, *snap, true));

  platform::log_printf("hs storage: set %08x at %.2f, %.2f, %.2f", h->key, pos.x, pos.y, pos.z);
  return h->key;
}

}  // namespace gz::game
