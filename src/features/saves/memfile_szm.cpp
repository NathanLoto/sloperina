#include "features/saves/memfile.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "core/binary.hpp"

namespace gz::features {

namespace {

constexpr std::array<u8, 7> kKindWidth = {4, 1, 4, 4, static_cast<u8>(kGdStrLen), 4, 12};

struct SzmHeader {
  char magic[4];
  u16 format;
  u16 header_size;
  u32 body_size;
  u32 body_crc;
  i8 child;
  u8 pad[3];
  char game[16];
  char sloperina[32];
  char map[kGdStrLen];
  char name[32];
};
static_assert(sizeof(SzmHeader) >= kSzmHeaderMin, "SzmHeader must be >= 164 bytes");
static_assert(sizeof(SzmHeader) == 164, "SzmHeader must match the .szm file's layout");

void copy_padded_str(std::span<char> dst, std::string_view src) noexcept {
  if (dst.empty())
    return;
  const usize n = std::min(src.size(), dst.size() - 1);
  if (n > 0)
    std::memcpy(dst.data(), src.data(), n);
  std::memset(dst.data() + n, 0, dst.size() - n);
}

bool valid_instance_id(u64 id) noexcept {
  return id != 0 && id != ~u64{0} && id != 0xFFFFFFFFull;
}

// Helper for writing TLV sections and sized sub-blocks into a BinaryWriter.
struct SzmWriter {
  BinaryWriter w;
  u8* base = nullptr;
  bool ok = true;

  explicit SzmWriter(std::span<u8> buf) noexcept : w(buf), base(buf.data()) {}

  void write_raw(std::span<const u8> src) noexcept {
    if (!ok || src.empty())
      return;
    if (!w.write_bytes(src))
      ok = false;
  }

  template <typename... T>
  void write(const T&... v) noexcept {
    (write_raw(bytes_of(v)), ...);
  }

  usize begin_sized() noexcept {
    const usize size_at = w.pos();
    write(u32{0});
    return size_at;
  }

  usize begin_section(u32 tag) noexcept {
    write(tag);
    return begin_sized();
  }

  void end_sized(usize size_at) noexcept {
    if (!ok)
      return;
    const u32 len = static_cast<u32>(w.pos() - (size_at + 4u));
    store_le(base + size_at, len);
  }
  void end_section(usize size_at) noexcept { end_sized(size_at); }

  void write_blob(std::span<const u8> src) noexcept {
    write(static_cast<u32>(src.size()));
    if (!src.empty() && src.data())
      write_raw(src);
  }
};

// Section-body reader: BinaryReader with bool-returning reads (the decoders chain them with ||)
// and the file's format version.
struct SzmReader {
  BinaryReader r{std::span<const u8>{}};
  u16 format = kSzmFormat;

  std::span<const u8> rest() const noexcept { return r.peek_rest(); }

  bool read_raw(std::span<u8> dst) noexcept {
    const auto bytes = r.read_bytes(dst.size());
    if (!bytes)
      return false;
    if (!dst.empty())
      std::memcpy(dst.data(), bytes->data(), dst.size());
    return true;
  }

  template <typename... T>
  bool read(T&... v) noexcept {
    return ([&](auto& d) noexcept {
      const auto x = r.read_le<std::remove_reference_t<decltype(d)>>();
      if (x)
        d = *x;
      return x.has_value();
    }(v) && ...);
  }

  bool read_sized(SzmReader& sub) noexcept {
    u32 len = 0;
    if (!read(len))
      return false;
    const auto bytes = r.read_bytes(len);
    if (!bytes)
      return false;
    sub = SzmReader{BinaryReader(*bytes), format};
    return true;
  }

  bool read_blob(std::span<u8> dst) noexcept {
    SzmReader blob{};
    return read_sized(blob) && blob.read_raw(dst);
  }
};

u32 read_records_hdr(const u8*& p, u32 size, u32 min_record, u32& record_out) noexcept {
  if (size < 4u)
    return 0;
  record_out = load_le<u32>(p);
  p += 4;
  return record_out >= min_record ? (size - 4u) / record_out : 0u;
}

bool decode_state(SzmReader& in, MemfileSlot& st) noexcept {
  std::array<char, kGdStrLen> start_buf{};
  u8 flags = 0;
  i32 child = -1;
  if (!in.read_raw(bytes_of(start_buf)) ||
      !in.read(st.x, st.y, st.z, st.fx, st.fz, flags, st.life, st.magic, st.nayru_left,
               st.nayru_total, st.time_sec, child)) {
    return false;
  }
  start_buf[kGdStrLen - 1] = '\0';
  st.start.assign(cstr_view(start_buf.data(), kGdStrLen));
  st.have_pos = (flags & szm::kStatePos) != 0;
  st.have_life = (flags & szm::kStateLife) != 0;
  st.have_magic = (flags & szm::kStateMagic) != 0;
  st.have_time = ((flags & szm::kStateTime) != 0) && st.time_sec < kDaySeconds;
  st.have_nayru = (flags & szm::kStateNayru) != 0;
  st.is_child = (child == 0 || child == 1) ? std::optional<bool>(child == 1) : std::nullopt;
  return true;
}

void decode_camera(SzmReader& in, MemfileSlot& st) noexcept {
  u8 cam = 0;
  u8 actions = 0;
  if (!in.read(cam) || !in.read_blob(st.camera) || !in.read_blob(st.comp_head) ||
      !in.read_blob(st.comp_turn) || !in.read(st.view, actions) || actions > kCameraActionsMax) {
    return;
  }
  for (u8 i = 0; i < actions; ++i) {
    SzmReader entry{};
    if (!in.read_sized(entry) || !entry.read(st.action_vtable[i], st.action_node_idx[i]) ||
        !entry.read_blob(st.action[i])) {
      return;
    }
  }
  st.camera_actions = static_cast<i32>(actions);
  st.have_camera = (cam & szm::kCamState) != 0;
  st.have_component = (cam & szm::kCamComponent) != 0;
}

bool decode_scalars(const u8* p, u32 size, MemfileSlot& st, MemfilePool& pool) noexcept {
  u32 record = 0;
  const u32 count = read_records_hdr(p, size, szm::kScalarRecordSize, record);
  if (count == 0)
    return true;
  st.s_scalars = MemfileBuf::alloc_array<SessionScalar>(pool, count);
  if (!st.s_scalars)
    return false;
  auto* dst = st.s_scalars.as<SessionScalar>();
  st.s_scalar_count = 0;
  for (u32 i = 0; i < count; ++i, p += record) {
    SessionScalar e{};
    e.hash = load_le<u32>(p);
    e.kind = p[4];
    e.width = p[5];
    std::memcpy(e.val.data(), p + 6, e.val.size());
    if (e.kind >= std::to_underlying(SessionKind::Count) ||
        e.kind == std::to_underlying(SessionKind::Str) || e.width != kKindWidth[e.kind]) {
      continue;
    }
    dst[st.s_scalar_count++] = e;
  }
  return true;
}

bool decode_strings(const u8* p, u32 size, MemfileSlot& st, MemfilePool& pool) noexcept {
  u32 record = 0;
  const u32 count = read_records_hdr(p, size, szm::kStringRecordSize, record);
  if (count == 0)
    return true;
  st.s_strs = MemfileBuf::alloc_array<SessionStr>(pool, count);
  if (!st.s_strs)
    return false;
  auto* dst = st.s_strs.as<SessionStr>();
  st.s_str_count = 0;
  for (u32 i = 0; i < count; ++i, p += record) {
    auto& e = dst[st.s_str_count++];
    e.hash = load_le<u32>(p);
    std::memcpy(e.val.data(), p + 4, kGdStrLen);
    e.val[kGdStrLen - 1] = '\0';
  }
  return true;
}

bool decode_actors(const u8* p, u32 size, MemfileSlot& st, MemfilePool& pool) noexcept {
  if (size < 5u)
    return true;
  u8 aflags = p[0];
  ++p;
  --size;
  u32 record = 0;
  u32 count = read_records_hdr(p, size, szm::kActorRecordMin, record);
  if (count > kMemfileActorsMax) {
    count = static_cast<u32>(kMemfileActorsMax);
    aflags |= szm::kActorsTruncated;
  }
  if (count > 0) {
    st.actors = MemfileBuf::alloc_array<MemfileActor>(pool, count);
    if (!st.actors)
      return false;
    auto* dst = st.actors.as<MemfileActor>();
    st.actor_count = 0;
    for (u32 i = 0; i < count; ++i, p += record) {
      MemfileActor e{};
      e.instance_id = load_le<u64>(p);
      std::memcpy(e.pos.data(), p + 8, 12);
      std::memcpy(e.rot.data(), p + 20, 36);
      e.life = load_le<i32>(p + 56);
      e.max_life = load_le<i32>(p + 60);
      e.state = p[64];
      e.flags = p[65];
      if (record >= 70u)
        e.name_hash = load_le<u32>(p + 66);
      if (record >= szm::kActorRecordSize) {
        e.bb_off = load_le<u32>(p + 70);
        e.bb_len = load_le<u32>(p + 74);
      } else {
        e.flags &= static_cast<u8>(~kActorFBb);
      }
      if (valid_instance_id(e.instance_id))
        dst[st.actor_count++] = e;
    }
  }
  st.have_actors = true;
  st.actors_truncated = (aflags & szm::kActorsTruncated) != 0;
  return true;
}

bool decode_cuccos(const u8* p, u32 size, MemfileSlot& st, MemfilePool& pool) noexcept {
  u32 record = 0;
  u32 count = read_records_hdr(p, size, szm::kCuccoRecordMin, record);
  if (count > kMemfileCuccosMax)
    count = static_cast<u32>(kMemfileCuccosMax);
  if (count == 0)
    return true;
  st.cuccos = MemfileBuf::alloc_array<MemfileCucco>(pool, count);
  if (!st.cuccos)
    return false;
  auto* dst = st.cuccos.as<MemfileCucco>();
  st.cucco_count = 0;
  for (u32 i = 0; i < count; ++i, p += record) {
    MemfileCucco c{};
    c.instance_id = load_le<u64>(p + 0);
    c.name_hash = load_le<u32>(p + 8);
    c.flags = p[12];
    c.model_fade_active = p[13];
    c.model_vis_flags = p[14];
    c.active_node = load_le<u16>(p + 16);
    std::memcpy(c.home_pos.data(), p + 20, 12);
    c.counter_val = load_le<f32>(p + 32);
    c.air_val = load_le<f32>(p + 36);
    c.landing_water_count = load_le<i32>(p + 40);
    c.model_alpha = load_le<f32>(p + 44);
    c.model_fade_step = load_le<f32>(p + 48);
    c.model_fade_flags = load_le<u32>(p + 52);
    if (record >= szm::kCuccoRecordSize) {
      c.water_1d0 = load_le<u16>(p + 56);
      c.water_190 = p[58];
      c.water_depth = load_le<f32>(p + 60);
    } else {
      c.flags &= static_cast<u8>(~kCuccoFWater);
    }
    if (valid_instance_id(c.instance_id))
      dst[st.cucco_count++] = c;
  }
  return true;
}

bool decode_held(SzmReader& in, MemfileSlot& st, MemfilePool& pool) noexcept {
  MemfileHeld h{};
  SzmReader abb{};
  SzmReader aibb{};
  if (!in.read(h.flags, h.instance_id, h.name_hash) ||
      !in.read_raw(bytes_of(h.pack_name)) ||
      !in.read(h.pos, h.rot, h.life, h.max_life) || !in.read_sized(abb) || !in.read_sized(aibb)) {
    return true;
  }
  h.pack_name[kHeldNameLen - 1] = '\0';
  if (h.pack_name[0] == '\0' && h.instance_id == 0)
    return true;
  const auto abb_bytes = abb.rest(), aibb_bytes = aibb.rest();
  if (abb_bytes.size() > kHeldBbMax || aibb_bytes.size() > kHeldBbMax)
    return true;
  if (!abb_bytes.empty()) {
    h.actor_bb = MemfileBuf::alloc(pool, abb_bytes.size());
    if (!h.actor_bb)
      return false;
    std::memcpy(h.actor_bb.data(), abb_bytes.data(), abb_bytes.size());
  }
  if (!aibb_bytes.empty()) {
    h.ai_bb = MemfileBuf::alloc(pool, aibb_bytes.size());
    if (!h.ai_bb)
      return false;
    std::memcpy(h.ai_bb.data(), aibb_bytes.data(), aibb_bytes.size());
  }
  if ((h.flags & kHeldFCucco) != 0) {
    h.cucco.instance_id = h.instance_id;
    h.cucco.name_hash = h.name_hash;
    h.cucco.active_node = 0xFFFFu;
    h.cucco.air_val = -1.0f;
    auto& c = h.cucco;
    if (!in.read(c.flags, c.model_fade_active, c.model_vis_flags, c.active_node, c.home_pos,
                 c.counter_val, c.air_val, c.landing_water_count, c.model_alpha, c.model_fade_step,
                 c.model_fade_flags)) {
      h.flags &= static_cast<u8>(~kHeldFCucco);
    } else if ((c.flags & kCuccoFWater) != 0 &&
               !in.read(c.water_1d0, c.water_190, c.water_depth)) {
      c.flags &= static_cast<u8>(~kCuccoFWater);
    }
  }
  h.valid = true;
  st.held = std::move(h);
  return true;
}

void decode_extra(SzmReader& in, MemfileSlot& st) noexcept {
  u8 xflags = 0;
  if (!in.read(xflags))
    return;
  if (in.read(st.vel) && (xflags & szm::kExtraVel) != 0)
    st.have_vel = true;
  if (in.read(st.fall) && (xflags & szm::kExtraFall) != 0)
    st.have_fall = true;
  if (in.read_raw(st.savepos_a) && in.read_raw(st.savepos_b) &&
      (xflags & szm::kExtraSavePos) != 0) {
    st.have_savepos = true;
  }
  if (in.read_raw(st.player_restart) && (xflags & szm::kExtraRestart) != 0) {
    st.have_restart = true;
  }
  if (in.read(st.rng) && (xflags & szm::kExtraRng) != 0 &&
      (st.rng[0] | st.rng[1] | st.rng[2] | st.rng[3]) != 0) {
    st.have_rng = true;
  }
  if (in.read(st.void_ring_hit, st.void_ring_point, st.void_ring_origin, st.void_ring_cell,
              st.void_ring_face, st.void_ring_phase) &&
      (xflags & szm::kExtraVoidRing) != 0) {
    st.void_ring_hit &= 1u;
    st.void_ring_phase %= 10u;
    if (!st.void_ring_hit ||
        (finite_coords(st.void_ring_point) && finite_coords(st.void_ring_origin))) {
      st.have_void_ring = true;
    }
  }
}

using HookSnap = game::HookshotRecordSnapshot;
static_assert(std::is_standard_layout_v<HookSnap>);

constexpr std::array<usize, 4> kHookBoolOffsets = {
    offsetof(HookSnap, tracked_storage),
    offsetof(HookSnap, have_hook),
    offsetof(HookSnap, bullet) + offsetof(game::HookshotBulletSnapshot, enabled),
    offsetof(HookSnap, bullet) + offsetof(game::HookshotBulletSnapshot, body_suppressed),
};

// The HOOK section: the snapshot version, its size and count, then each saved snapshot's bytes. A
// snapshot whose version, weapon or bools don't check out is skipped.
void decode_hookshot(SzmReader& in, MemfileSlot& st) noexcept {
  u32 version = 0;
  u32 size = 0;
  u8 count = 0;
  if (!in.read(version, size, count) || version != game::kHookshotSnapshotVersion || size != sizeof(HookSnap))
    return;
  for (u8 i = 0; i < count; ++i) {
    const auto raw = in.r.read_bytes(sizeof(HookSnap));
    if (!raw)
      return;
    const u8* p = raw->data();
    if (load_le<u32>(p + offsetof(HookSnap, version)) != game::kHookshotSnapshotVersion ||
        !std::ranges::all_of(kHookBoolOffsets, [p](usize off) noexcept { return p[off] <= 1u; })) {
      continue;
    }
    const u32 key = load_le<u32>(p + offsetof(HookSnap, key));
    for (usize w = 0; w < game::kHookshotWeapons.size(); ++w) {
      if (game::kHookshotWeapons[w].key == key && st.hookshot[w].version == 0)
        std::memcpy(&st.hookshot[w], p, sizeof(HookSnap));
    }
  }
}

// The GDAT section.
void write_game_data(SzmWriter& o, const MemfileSlot& st) noexcept {
  const usize at = o.begin_section(szm::kGameData);
  if (st.save_buf && !st.save_buf.empty())
    o.write_raw(st.save_buf.span());
  o.end_section(at);
}

// The SSCL section.
void write_scalars(SzmWriter& o, const MemfileSlot& st) noexcept {
  const usize at = o.begin_section(szm::kScalars);
  const u32 record = szm::kScalarRecordSize;
  o.write(record);
  if (st.s_scalars && st.s_scalar_count > 0) {
    for (const SessionScalar& e : std::span(st.s_scalars.as<SessionScalar>(), st.s_scalar_count)) {
      o.write(e.hash, e.kind, e.width);
      o.write_raw(e.val);
    }
  }
  o.end_section(at);
}

// The SSTR section.
void write_strings(SzmWriter& o, const MemfileSlot& st) noexcept {
  const usize at = o.begin_section(szm::kStrings);
  const u32 record = szm::kStringRecordSize;
  o.write(record);
  if (st.s_strs && st.s_str_count > 0) {
    for (const SessionStr& e : std::span(st.s_strs.as<SessionStr>(), st.s_str_count)) {
      o.write(e.hash);
      o.write_raw(bytes_of(e.val));
    }
  }
  o.end_section(at);
}

// The STAT section.
void write_state(SzmWriter& o, const MemfileSlot& st) noexcept {
  const usize at = o.begin_section(szm::kState);
  const u8 flags = (st.have_pos ? szm::kStatePos : 0u) | (st.have_life ? szm::kStateLife : 0u) |
                   (st.have_magic ? szm::kStateMagic : 0u) |
                   (st.have_time ? szm::kStateTime : 0u) |
                   (st.have_nayru ? szm::kStateNayru : 0u);
  std::array<char, kGdStrLen> start_buf{};
  copy_padded_str(start_buf, st.start.view());
  o.write_raw(bytes_of(start_buf));
  o.write(st.x, st.y, st.z, st.fx, st.fz, flags, st.life, st.magic, st.nayru_left,
          st.nayru_total, st.time_sec, szm_child(st));
  o.end_section(at);
}

// The CAMR section.
void write_camera(SzmWriter& o, const MemfileSlot& st) noexcept {
  const usize at = o.begin_section(szm::kCamera);
  const u8 cam =
      (st.have_camera ? szm::kCamState : 0u) | (st.have_component ? szm::kCamComponent : 0u);
  const u8 actions =
      static_cast<u8>(std::clamp(st.camera_actions, 0, static_cast<i32>(kCameraActionsMax)));
  o.write(cam);
  o.write_blob(st.camera);
  o.write_blob(st.comp_head);
  o.write_blob(st.comp_turn);
  o.write(st.view, actions);
  for (u8 i = 0; i < actions; ++i) {
    const usize entry = o.begin_sized();
    o.write(st.action_vtable[i], st.action_node_idx[i]);
    o.write_blob(st.action[i]);
    o.end_sized(entry);
  }
  o.end_section(at);
}

// The ACTR section.
void write_actors(SzmWriter& o, const MemfileSlot& st) noexcept {
  if (!st.have_actors)
    return;
  const usize at = o.begin_section(szm::kActors);
  const u8 aflags = st.actors_truncated ? szm::kActorsTruncated : 0u;
  const u32 record = szm::kActorRecordSize;
  o.write(aflags, record);
  if (st.actors && st.actor_count > 0) {
    for (const MemfileActor& e : std::span(st.actors.as<MemfileActor>(), st.actor_count)) {
      o.write(e.instance_id, e.pos, e.rot, e.life, e.max_life, e.state, e.flags, e.name_hash,
              e.bb_off, e.bb_len);
    }
  }
  o.end_section(at);
}

// The ABBD section.
void write_actor_bb(SzmWriter& o, const MemfileSlot& st) noexcept {
  if (!(st.actor_bb && !st.actor_bb.empty()))
    return;
  const usize at = o.begin_section(szm::kActorBb);
  o.write_raw(st.actor_bb.span());
  o.end_section(at);
}

// The CUCO section.
void write_cuccos(SzmWriter& o, const MemfileSlot& st) noexcept {
  if (!(st.cuccos && st.cucco_count > 0))
    return;
  const usize at = o.begin_section(szm::kCucco);
  const u32 record = szm::kCuccoRecordSize;
  o.write(record);
  for (const MemfileCucco& c : std::span(st.cuccos.as<MemfileCucco>(), st.cucco_count)) {
    o.write(c.instance_id, c.name_hash, c.flags, c.model_fade_active, c.model_vis_flags, u8{0},
            c.active_node, u16{0}, c.home_pos, c.counter_val, c.air_val, c.landing_water_count,
            c.model_alpha, c.model_fade_step, c.model_fade_flags, c.water_1d0, c.water_190, u8{0},
            c.water_depth);
  }
  o.end_section(at);
}

// The HELD section.
void write_held(SzmWriter& o, const MemfileSlot& st) noexcept {
  if (!st.held.valid)
    return;
  const auto& h = st.held;
  const usize at = o.begin_section(szm::kHeld);
  o.write(h.flags, h.instance_id, h.name_hash);
  o.write_raw(bytes_of(h.pack_name));
  o.write(h.pos, h.rot, h.life, h.max_life);
  o.write_blob(h.actor_bb.span());
  o.write_blob(h.ai_bb.span());
  if ((h.flags & kHeldFCucco) != 0) {
    const auto& c = h.cucco;
    o.write(c.flags, c.model_fade_active, c.model_vis_flags, c.active_node, c.home_pos,
            c.counter_val, c.air_val, c.landing_water_count, c.model_alpha, c.model_fade_step,
            c.model_fade_flags);
    if ((c.flags & kCuccoFWater) != 0)
      o.write(c.water_1d0, c.water_190, c.water_depth);
  }
  o.end_section(at);
}

// The HOOK section.
void write_hookshot(SzmWriter& o, const MemfileSlot& st) noexcept {
  const auto saved = std::ranges::count_if(st.hookshot, [](const HookSnap& s) noexcept { return s.version != 0; });
  if (saved == 0)
    return;
  const usize at = o.begin_section(szm::kHookshot);
  o.write(game::kHookshotSnapshotVersion, static_cast<u32>(sizeof(HookSnap)), static_cast<u8>(saved));
  for (const HookSnap& s : st.hookshot) {
    if (s.version != 0)
      o.write_raw(bytes_of(s));
  }
  o.end_section(at);
}

// The XTRA section.
void write_extra(SzmWriter& o, const MemfileSlot& st) noexcept {
  if (!(st.have_vel || st.have_fall || st.have_savepos || st.have_restart || st.have_rng ||
      st.have_void_ring))
    return;
  const usize at = o.begin_section(szm::kExtra);
  const u8 xflags =
      (st.have_vel ? szm::kExtraVel : 0u) | (st.have_fall ? szm::kExtraFall : 0u) |
      (st.have_savepos ? szm::kExtraSavePos : 0u) |
      (st.have_restart ? szm::kExtraRestart : 0u) | (st.have_rng ? szm::kExtraRng : 0u) |
      (st.have_void_ring ? szm::kExtraVoidRing : 0u);
  o.write(xflags, st.vel, st.fall);
  o.write_raw(st.savepos_a);
  o.write_raw(st.savepos_b);
  o.write_raw(st.player_restart);
  o.write(st.rng, st.void_ring_hit, st.void_ring_point, st.void_ring_origin, st.void_ring_cell,
          st.void_ring_face, st.void_ring_phase);
  o.end_section(at);
}

}  // namespace

std::string_view szm_error_message(SzmError err) noexcept {
  switch (err) {
    case SzmError::NotAMemfile:
      return "that file isn't a memfile";
    case SzmError::NeedsNewerSloperina:
      return "that memfile needs a newer sloperina";
    case SzmError::OldTestBuild:
      return "that memfile was made by a test build of sloperina";
    case SzmError::WrongGameVersion:
      return "that memfile is for another version of the game";
    case SzmError::Damaged:
      return "that memfile is damaged";
    case SzmError::UnreadableGameData:
      return "that memfile's game data isn't readable";
    case SzmError::OutOfMemory:
      return "not enough memory for that memfile";
    case SzmError::BufferTooSmall:
      return "memfile output buffer too small";
  }
  return "that memfile is damaged";
}

u32 szm_crc32(std::span<const u8> data) noexcept {
  u32 c = ~u32{0};
  for (u8 b : data) {
    c ^= b;
    for (int k = 0; k < 8; ++k)
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

Result<usize, SzmError> encode_szm(const MemfileSlot& st, std::string_view name,
                                   std::string_view game_version,
                                   std::string_view sloperina_version,
                                   std::span<u8> out) noexcept {
  if (out.size() < sizeof(SzmHeader))
    return Err(SzmError::BufferTooSmall);

  SzmWriter o(out);
  // Reserve header space; filled in once body size & CRC-32 are known.
  SzmHeader zero_hdr{};
  o.write(zero_hdr);
  write_game_data(o, st);
  write_scalars(o, st);
  write_strings(o, st);
  write_state(o, st);
  write_camera(o, st);
  write_actors(o, st);
  write_actor_bb(o, st);
  write_cuccos(o, st);
  write_held(o, st);
  write_extra(o, st);
  write_hookshot(o, st);

  if (!o.ok)
    return Err(SzmError::BufferTooSmall);

  const usize total_size = o.w.pos();
  SzmHeader h{};
  std::memcpy(h.magic, kSzmMagic.data(), 4);
  h.format = kSzmFormat;
  h.header_size = static_cast<u16>(sizeof(SzmHeader));
  h.body_size = static_cast<u32>(total_size - sizeof(SzmHeader));
  h.body_crc = szm_crc32({out.data() + sizeof(SzmHeader), h.body_size});
  h.child = static_cast<i8>(szm_child(st));
  copy_padded_str(h.game, game_version);
  copy_padded_str(h.sloperina, sloperina_version);
  copy_padded_str(h.map, st.map.view());
  copy_padded_str(h.name, name);
  std::memcpy(out.data(), &h, sizeof(SzmHeader));
  return total_size;
}

Result<MemfileBuf, SzmError> encode_szm_alloc(const MemfileSlot& st, std::string_view name,
                                              std::string_view game_version,
                                              std::string_view sloperina_version,
                                              MemfilePool& pool) noexcept {
  const usize cap = sizeof(SzmHeader) + st.save_buf.size() +
                    st.s_scalar_count * szm::kScalarRecordSize +
                    st.s_str_count * szm::kStringRecordSize +
                    st.actor_count * szm::kActorRecordSize + st.actor_bb.size() +
                    st.cucco_count * szm::kCuccoRecordSize + st.held.actor_bb.size() +
                    st.held.ai_bb.size() + kCameraActionsMax * (16u + kActionBytes) +
                    sizeof(st.hookshot) + szm::kSlackBytes;
  auto buf = MemfileBuf::alloc(pool, cap);
  if (!buf)
    return Err(SzmError::OutOfMemory);
  auto sz = encode_szm(st, name, game_version, sloperina_version, buf.span());
  if (!sz)
    return Err(sz.error());
  buf.shrink(*sz);
  return buf;
}

Result<void, SzmError> decode_szm(std::span<const u8> in, MemfileSlot& out_slot,
                                  std::string_view expected_game_version,
                                  MemfilePool& pool) noexcept {
  out_slot.clear();

  if (in.size() < kSzmHeaderMin)
    return Err(SzmError::NotAMemfile);

  SzmHeader h{};
  std::memcpy(&h, in.data(), kSzmHeaderMin);
  if (std::memcmp(h.magic, kSzmMagic.data(), 4) != 0 || h.header_size < kSzmHeaderMin ||
      h.header_size > in.size()) {
    return Err(SzmError::NotAMemfile);
  }
  const usize hdr_copy = h.header_size < sizeof(SzmHeader) ? h.header_size : sizeof(SzmHeader);
  std::memcpy(&h, in.data(), hdr_copy);

  if (h.format > kSzmFormat)
    return Err(SzmError::NeedsNewerSloperina);
  if (h.format < kSzmFormatMin)
    return Err(SzmError::OldTestBuild);

  h.game[sizeof(h.game) - 1] = '\0';
  if (!expected_game_version.empty() &&
      cstr_view(h.game, sizeof(h.game)) != expected_game_version) {
    return Err(SzmError::WrongGameVersion);
  }

  const usize body_avail = in.size() - h.header_size;
  if (h.body_size != body_avail ||
      szm_crc32({in.data() + h.header_size, h.body_size}) != h.body_crc) {
    return Err(SzmError::Damaged);
  }

  const auto fail = [&](SzmError e) noexcept {
    out_slot.clear();
    return Err(e);
  };
  bool have_state = false;
  bool seen_scalars = false;
  bool seen_strs = false;
  bool seen_actors = false;

  BinaryReader sections(in.subspan(h.header_size));
  while (!sections.eof()) {
    const auto tag_r = sections.read_le<u32>();
    const auto size_r = sections.read_le<u32>();
    const auto body_r = size_r.and_then([&](u32 n) { return sections.read_bytes(n); });
    if (!tag_r || !body_r)
      return fail(SzmError::Damaged);
    const u32 tag = *tag_r;
    const u32 size = *size_r;
    const u8* body = body_r->data();
    SzmReader sub{BinaryReader(*body_r), h.format};

    if (tag == szm::kGameData) {
      if (out_slot.save_buf || size < 16u || size > kGdMaxSaveBuf)
        return fail(SzmError::UnreadableGameData);
      if (load_le<u32>(body) != kGdSaveMagic)
        return fail(SzmError::UnreadableGameData);
      out_slot.save_buf = MemfileBuf::alloc(pool, size);
      if (!out_slot.save_buf)
        return fail(SzmError::OutOfMemory);
      std::memcpy(out_slot.save_buf.data(), body, size);
    } else if (tag == szm::kScalars && !seen_scalars) {
      seen_scalars = true;
      if (!decode_scalars(body, size, out_slot, pool))
        return fail(SzmError::OutOfMemory);
    } else if (tag == szm::kStrings && !seen_strs) {
      seen_strs = true;
      if (!decode_strings(body, size, out_slot, pool))
        return fail(SzmError::OutOfMemory);
    } else if (tag == szm::kState) {
      have_state = decode_state(sub, out_slot);
    } else if (tag == szm::kCamera) {
      decode_camera(sub, out_slot);
    } else if (tag == szm::kActors && !seen_actors) {
      seen_actors = true;
      if (!decode_actors(body, size, out_slot, pool))
        return fail(SzmError::OutOfMemory);
    } else if (tag == szm::kActorBb && !out_slot.actor_bb) {
      if (size > 0 && size <= kMemfileBbPoolMax) {
        out_slot.actor_bb = MemfileBuf::alloc(pool, size);
        if (!out_slot.actor_bb)
          return fail(SzmError::OutOfMemory);
        std::memcpy(out_slot.actor_bb.data(), body, size);
      }
    } else if (tag == szm::kCucco && !out_slot.cuccos) {
      if (!decode_cuccos(body, size, out_slot, pool))
        return fail(SzmError::OutOfMemory);
    } else if (tag == szm::kHeld && !out_slot.held.valid) {
      if (!decode_held(sub, out_slot, pool))
        return fail(SzmError::OutOfMemory);
    } else if (tag == szm::kExtra) {
      decode_extra(sub, out_slot);
    } else if (tag == szm::kHookshot) {
      decode_hookshot(sub, out_slot);
    }
  }

  if (!out_slot.save_buf || !have_state)
    return fail(SzmError::Damaged);
  h.map[kGdStrLen - 1] = '\0';
  const auto map_sv = cstr_view(h.map, kGdStrLen);
  if (map_sv.empty())
    return fail(SzmError::Damaged);
  out_slot.map.assign(map_sv);
  out_slot.occupied = true;
  return {};
}

}  // namespace gz::features
