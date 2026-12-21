#include "features/link/hsstore.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <span>

#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "core/string.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/hookshot.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "platform/log.hpp"
#include "platform/memory.hpp"
#include "render/ui_frame.hpp"
#include "render/overlay3d.hpp"

// Hookshot storage (1.0; read live).
//
// Link's AI component A = [[actor+0x270]+0x3D8] keeps a small hash map of records: buckets at [A+0x20],
// 0x38 bytes each (+0 the key, +8 how many records, +0x10 the records), count A+0x2C. In the hookshot's
// record: +0xD8 u8 1 while a shot runs; +0xDE u8 the hook state (0 idle, 2 flying out, 3 pulling, 4
// coming back); +0xE0 u8 1 = ready (a shot clears it as it starts and sets it again when it ends, not
// always: a shot that ends with Link climbing a net leaves it clear too, so storage is told by the hook
// state instead); +0xAC the spot the shot aimed at. A hit on the shot's first frame (a bomb's DamageM)
// ends it before the hook flies: that is storage.
//
// Force: on the frame a shot starts without storage held it writes a medium hit into Link's hit
// component H = [actor+0x270]+0x2B8: the words a real bomb's DamageM wrote there (recorded live on 1.0),
// with the frame numbers made current, the bomb put in front of Link and his own pointers. The level
// alone (H+0x2D1 = 2) isn't enough: the reaction selector also reads the hit's contact records.
namespace gz::features {

namespace {

using game::hsoff::kRecActive;
using game::hsoff::kRecReady;
using game::hsoff::kRecStart;
using game::hsoff::kRecState;
using game::hsoff::kRecTarget;

constexpr usize kHSize = 0x1D20;

// The medium hit, as a bomb left it in H (1.0).
enum class W : u8 { Raw, Frame, Vt, H64, Pos, Dir };
struct HitWord {
  u16 off;
  W kind;
  u32 value;
};
constexpr auto kHitWords = std::to_array<HitWord>({
    {0x0A0, W::Raw, 0xE7},       {0x0B8, W::Raw, 0xE7},       {0x0DC, W::Raw, 0x100},
    {0x0E0, W::Raw, 0x10},       {0x0E4, W::Raw, 0x1080000},  {0x0E8, W::Frame, 0},
    {0x0EC, W::Raw, 2},          {0x108, W::Vt, 0},           {0x118, W::Raw, 0xE7},
    {0x128, W::Pos, 0},  // Link's own position
    {0x134, W::Raw, 0x3F7D8D7E}, {0x148, W::Vt, 0},           {0x164, W::Frame, 0},
    {0x184, W::Raw, 0xBF365606}, {0x198, W::Raw, 1},          {0x200, W::Frame, 0},
    {0x224, W::Raw, 8},          {0x228, W::Raw, 1},          {0x248, W::Raw, 0xE7},
    {0x250, W::Raw, 0x10},       {0x254, W::Raw, 0x1080000},  {0x27C, W::Pos, 0},
    {0x288, W::Dir, 0},          {0x2A0, W::Pos, 0},          {0x2AC, W::Dir, 0},
    {0x2B8, W::Raw, 0x343FD},    {0x2BC, W::Raw, 0x10100},    {0x2C0, W::Raw, 0x80},
    {0x2C4, W::Frame, 0},        {0x2C8, W::Raw, 2},          {0x2CC, W::Raw, 0x3000000},
    {0x2D0, W::Raw, 0x10207},  // byte 0x2D1: level 2, medium
    {0x2D8, W::H64, 0x2F8},      {0x2E0, W::H64, 0x400},      {0x2F0, W::Raw, 1},
    {0x2F8, W::Raw, 0},          {0x2FC, W::Raw, 0},          {0x31C, W::Frame, 0},
    {0x338, W::Vt, 0},           {0x348, W::Raw, 0xE7},       {0x350, W::Pos, 0},
    {0x35C, W::Dir, 0},          {0x3C8, W::Pos, 0},          {0x3D4, W::Dir, 0},
});
// Where the recording had Link, the contact point and its vectors; the direction 0x288 points from
// Link to the bomb.
constexpr Vec3 kRecLink{-15.208672f, 103.9f, -52.467163f};
constexpr Vec3 kRecContact{-16.383236f, 104.33767f, -52.167282f};
constexpr Vec3 kRecDir{-0.911341f, 0.339585f, 0.232677f};
constexpr Vec3 kRecPush{-2.687742f, -0.546574f, -0.596417f};

constexpr std::string_view kHookName = "Shootable_Hook";
constexpr u32 kHookState = 0x2C;  // 4, 5 out; 6 put away
constexpr u32 kHookOutFirst = 4;
constexpr u32 kHookOutLast = 5;
constexpr usize kMaxHooks = 8;
constexpr f32 kHookBox = 0.12f;  // metres, half the box's side
constexpr f32 kHookCross = 0.10f;
constexpr f32 kAimCross = 0.06f;
constexpr f32 kNearLink = 40.0f;  // hooks further off (or at the origin, never placed) are left out
constexpr usize kMaxLines = 96;

constexpr u32 kColHook = 0xFFFFD91Au;      // gold: the hook out
constexpr u32 kColHookIdle = 0xFF999999u;  // grey: a hook put away, where it was left
constexpr u32 kColHookAim = 0xFFFF4D4Du;   // red: the shot's start and aimed spot

uptr weapon_record(u32 key) noexcept {
  return game::hookshot_weapon_record(game::active_env(), key);
}

u8 u8_at(uptr a) noexcept { return game::active_env().read_or<u8>(a); }
Vec3 vec_at(uptr a) noexcept { return game::active_env().read_or<Vec3>(a); }

// (x, z) turned by the complex number (cr, ci).
Vec3 turn(Vec3 in, f32 cr, f32 ci) noexcept { return {in.x * cr - in.z * ci, in.y, in.x * ci + in.z * cr}; }

// Writes the medium hit into Link's hit component, with the bomb in front of him.
bool medium_hit() noexcept {
  const auto& env = game::active_env();
  if (!env || !env.build->hs_hit_vt)
    return false;
  const uptr actor = game::link_actor();
  const uptr h = actor ? env.follow(actor, {game::off::kActorComponents, game::off::kCompBase}).value_or(0) : 0;
  const auto pos = actor ? env.read_opt<Vec3>(actor + game::off::kActorPos) : std::nullopt;
  const auto facing = game::link_facing();
  if (!h || (h & 7u) != 0 || !env.mem->is_mapped(h, kHSize, platform::MemPerm::ReadWrite) || !pos ||
      !facing) {
    return false;
  }
  // the turn that takes the recorded direction (x, z) onto his facing
  f32 tx = kRecDir.x;
  f32 tz = kRecDir.z;
  const f32 tl = fast_sqrtf(tx * tx + tz * tz);
  tx /= tl;
  tz /= tl;
  const f32 fx = static_cast<f32>(facing->fx);
  const f32 fz = static_cast<f32>(facing->fz);
  const f32 cr = fx * tx + fz * tz;
  const f32 ci = fz * tx - fx * tz;
  const Vec3 contact = turn(kRecContact - kRecLink, cr, ci) + *pos;
  const Vec3 dir = turn(kRecDir, cr, ci);
  const Vec3 push = turn(kRecPush, cr, ci);
  const u32 frame = game::frame_counter() + 1;
  auto& mem = *env.mem;
  for (const HitWord& w : kHitWords) {
    const uptr at = h + w.off;
    switch (w.kind) {
      case W::Raw:
        (void)mem.write<u32>(at, w.value);
        break;
      case W::Frame:
        (void)mem.write<u32>(at, frame);
        break;
      case W::Vt:
        (void)mem.write<u64>(at, env.main_base + *env.build->hs_hit_vt);
        break;
      case W::H64:
        (void)mem.write<u64>(at, h + w.value);
        break;
      case W::Pos:
        (void)mem.write<Vec3>(at, w.off == 0x128 ? *pos : contact);
        break;
      case W::Dir:
        (void)mem.write<Vec3>(at, (w.off == 0x2AC || w.off == 0x3D4) ? push : dir);
        break;
    }
  }
  return true;
}

bool finite3(Vec3 v) noexcept {
  for (const f32 c : {v.x, v.y, v.z}) {
    if (!(c == c) || c > 1e6f || c < -1e6f)
      return false;
  }
  return true;
}

bool near_link(Vec3 p, Vec3 link) noexcept {
  return finite3(p) && !(p.x == 0.0f && p.y == 0.0f && p.z == 0.0f) &&
         (p - link).len_sq() < kNearLink * kNearLink;
}

// The hook out now, if there is one near Link.
std::optional<Vec3> hook_out_pos() noexcept {
  const auto link = game::link_drawn_pos();
  if (!link)
    return std::nullopt;
  std::array<uptr, kMaxHooks> hooks{};
  const usize n = game::actors_named(kHookName, hooks);
  for (const uptr hook : std::span(hooks).first(n)) {
    const u32 state = game::active_env().read_or<u32>(hook + kHookState);
    if (state < kHookOutFirst || state > kHookOutLast)
      continue;
    const Vec3 p = vec_at(hook + game::off::kActorPos);
    if (near_link(p, *link))
      return p;
  }
  return std::nullopt;
}

void on_force_set(bool on) noexcept { g_hsstore.force_storage = on && g_hsstore.force_available(); }

}  // namespace

constinit HsStoreFeature g_hsstore{};

int HsStoreFeature::have() const noexcept {
  int have = -1;
  for (const Track& t : track_)
    have = std::max(have, t.have);
  return have;
}

bool HsStoreFeature::storage_held(u32 weapon_key) const noexcept {
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    if (game::kHookshotWeapons[i].key == weapon_key)
      return track_[i].have > 0;
  }
  return false;
}

bool HsStoreFeature::force_available() const noexcept {
  const auto& env = game::active_env();
  return env && env.build->hs_hit_vt.has_value();
}

bool HsStoreFeature::set_storage_available() const noexcept {
  return game::hookshot_apply_supported(game::active_env());
}

void HsStoreFeature::sync_storage_state(u32 weapon_key, bool stored) noexcept {
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    if (game::kHookshotWeapons[i].key != weapon_key)
      continue;
    Track& w = track_[i];
    w.stored = stored;
    w.have = stored ? 1 : 0;
    w.last_active = false;
    w.shot_on = false;
    break;
  }
}

Result<void, game::HookshotError> HsStoreFeature::set_storage_at(Vec3 pos) noexcept {
  GZ_TRY(key, game::set_hookshot_storage_at(game::active_env(), pos));
  sync_storage_state(key, true);
  return {};
}

std::optional<HookshotState> HsStoreFeature::read_state() const noexcept {
  const int h = have();
  if (h < 0)
    return std::nullopt;
  HookshotState hs{};
  hs.stored = h > 0;
  for (const auto& w : game::kHookshotWeapons) {
    if (const uptr rec = weapon_record(w.key)) {
      hs.active = u8_at(rec + kRecActive) != 0;
      hs.hook_state = u8_at(rec + kRecState);
      hs.aim_pos = vec_at(rec + kRecTarget);
      break;
    }
  }
  return hs;
}

void HsStoreFeature::weapon_frame(usize i) noexcept {
  Track& w = track_[i];
  const char* name = game::kHookshotWeapons[i].name;
  const uptr rec = weapon_record(game::kHookshotWeapons[i].key);
  if (!rec) {
    w.have = -1;
    w.last_active = w.shot_on = false;
    return;
  }
  const bool active = u8_at(rec + kRecActive) != 0;
  const bool ready = u8_at(rec + kRecReady) != 0;
  const u8 state = u8_at(rec + kRecState);
  if (!active && ready)
    w.stored = false;

  if (active && !w.last_active) {  // a shot starts
    w.shot_on = true;
    w.shot_used = w.stored;
    w.shot_forced = false;
    w.shot_states = 0;
    w.shot_frames = 0;
    if (force_storage && !w.stored && state == 0) {
      w.shot_forced = medium_hit();
      if (!w.shot_forced)
        platform::log_printf("hs storage: couldn't write the hit (no hit component)");
    }
  }
  if (w.shot_on) {
    w.shot_states = static_cast<u8>(w.shot_states | (1u << (state & 7u)));
    ++w.shot_frames;
    if (!active) {  // it ended: cancelled before the hook flew is storage
      if (w.shot_used) {
        platform::log_printf("hs storage: that %s storage was %s", name,
                             (w.shot_states & 4u) ? "fake (the hook flew)" : "real (no flying)");
      }
      w.stored = w.shot_states == 1;
      platform::log_printf("hs storage: %s shot (%s%s): %d frames, hook states%s%s%s%s%s", name,
                           w.shot_used ? "used storage" : "fresh", w.shot_forced ? ", hit" : "", w.shot_frames,
                           (w.shot_states & 1u) ? " 0" : "", (w.shot_states & 4u) ? " 2 (flew)" : "",
                           (w.shot_states & 8u) ? " 3 (pulled)" : "", (w.shot_states & 16u) ? " 4 (came back)" : "",
                           w.stored ? " -> storage" : "");
      w.shot_on = false;
    }
  }
  const int have = (w.stored && !active && !ready) ? 1 : 0;
  if (have != w.have && w.have >= 0) {
    if (have) {
      const Vec3 t = vec_at(rec + kRecTarget);
      platform::log_printf("hs storage: %s on, aimed at %.2f, %.2f, %.2f", name, static_cast<double>(t.x),
                           static_cast<double>(t.y), static_cast<double>(t.z));
      render::post_notice("hookshot storage");
    } else {
      platform::log_printf("hs storage: %s off (%s)", name, active ? "a shot used it" : "cleared");
    }
  }
  w.have = have;
  w.last_active = active;
}

// While a shot runs, the hook's furthest point from where the shot started.
void HsStoreFeature::hook_track_frame() noexcept {
  bool active = false;
  uptr rec = 0;
  for (usize i = 0; i < game::kHookshotWeapons.size() && !active; ++i) {
    rec = weapon_record(game::kHookshotWeapons[i].key);
    active = rec && u8_at(rec + kRecActive) != 0;
  }
  if (!active) {
    hook_shot_on_ = false;
    return;
  }
  const auto p = hook_out_pos();
  if (!p)
    return;
  const f32 d = (*p - vec_at(rec + kRecStart)).len_sq();
  if (!hook_shot_on_ || d >= hook_far_dist_) {  // a new shot starts again from its first point
    hook_far_ = *p;
    hook_far_dist_ = d;
    have_hook_far_ = true;
  }
  hook_shot_on_ = true;
}

void HsStoreFeature::on_frame(bool /*menu_open*/) noexcept {
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i)
    weapon_frame(i);
  hook_track_frame();
}

std::optional<Vec3> HsStoreFeature::hook_pos() const noexcept {
  if (const auto p = hook_out_pos())
    return p;
  if (!have_hook_far_)
    return std::nullopt;
  return hook_far_;
}

void HsStoreFeature::on_overlay(render::Overlay3D& ov) noexcept {
  const auto link = game::link_drawn_pos();
  if (!show_overlay || !link)
    return;
  usize lines = 0;
  auto line = [&](Vec3 a, Vec3 b, u32 col) noexcept {
    if (lines < kMaxLines) {
      ov.line(a, b, col, false);
      ++lines;
    }
  };
  auto cross = [&](Vec3 p, f32 r, u32 col) noexcept {
    line({p.x - r, p.y, p.z}, {p.x + r, p.y, p.z}, col);
    line({p.x, p.y - r, p.z}, {p.x, p.y + r, p.z}, col);
    line({p.x, p.y, p.z - r}, {p.x, p.y, p.z + r}, col);
  };
  auto box = [&](Vec3 p, f32 r, u32 col) noexcept {
    const std::array<f32, 3> c = {p.x, p.y, p.z};
    for (int axis = 0; axis < 3; ++axis) {  // the 4 edges along each axis
      for (int s = 0; s < 4; ++s) {
        const int u = (axis + 1) % 3;
        const int v = (axis + 2) % 3;
        std::array<f32, 3> a;
        std::array<f32, 3> b;
        a[axis] = c[axis] - r;
        b[axis] = c[axis] + r;
        a[u] = b[u] = c[u] + ((s & 1) ? r : -r);
        a[v] = b[v] = c[v] + ((s & 2) ? r : -r);
        line({a[0], a[1], a[2]}, {b[0], b[1], b[2]}, col);
      }
    }
  };

  // each weapon's start and aimed spot, while a shot runs or storage holds it
  Vec3 start{};
  bool have_start = false;
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    const uptr rec = weapon_record(game::kHookshotWeapons[i].key);
    if (!rec || !(u8_at(rec + kRecActive) || track_[i].have > 0))
      continue;
    const Vec3 a = vec_at(rec + kRecStart);
    const Vec3 b = vec_at(rec + kRecTarget);
    if (!near_link(a, *link) || !near_link(b, *link))
      continue;
    line(a, b, kColHookAim);
    cross(b, kAimCross, kColHookAim);
    if (u8_at(rec + kRecActive)) {
      start = a;
      have_start = true;
    }
  }

  // the hooks: out first, so the budget keeps them
  std::array<uptr, kMaxHooks> hooks{};
  const usize n = game::actors_named(kHookName, hooks);
  for (int pass = 0; pass < 2; ++pass) {
    for (const uptr hook : std::span(hooks).first(n)) {
      const u32 state = game::active_env().read_or<u32>(hook + kHookState);
      const bool hook_out = state >= kHookOutFirst && state <= kHookOutLast;
      if (hook_out != (pass == 0))
        continue;
      const Vec3 p = vec_at(hook + game::off::kActorPos);
      if (!near_link(p, *link))
        continue;
      if (hook_out) {
        box(p, kHookBox, kColHook);
        if (have_start)  // the chain
          line(start, p, kColHook);
      } else {
        cross(p, kHookCross, kColHookIdle);
      }
    }
  }
}

void HsStoreFeature::on_menu(app::MenuBuilder& root) noexcept {
  root.submenu("link", [&](app::MenuBuilder& link) {
    link.submenu("scene interaction", [&](app::MenuBuilder& sub) {
      sub.setting_toggle("show hookshot hook", show_overlay)
          .hint("gold box: the hook out; grey cross: where a hook was put away; red: the shot's aim");
    });
    // 1.0.0 only: hidden where the trick doesn't work.
    if (force_available()) {
      link.submenu("actions", [&](app::MenuBuilder& sub) {
        sub.check("force hookshot storage", [this]() noexcept { return force_storage; }, on_force_set)
            .hint("a bomb's medium hit the moment a hookshot shot starts");
      });
    }
  });
}

void HsStoreFeature::on_settings(app::SettingsVisitor& v) noexcept {
  v.visit("hookshot_hook_shown", show_overlay);
}

bool HsStoreFeature::remote_hsstore(std::string_view /*args*/, StringSink& out) noexcept {
  auto st = read_state();
  if (!st.has_value()) {
    out.cat("hsstore=N/A\n");
    return true;
  }
  std::array<char, 96> buf{};
  std::snprintf(buf.data(), buf.size(), "hsstore active=%d stored=%d state=%u aim=(%.1f,%.1f,%.1f)\n",
                st->active ? 1 : 0, st->stored ? 1 : 0, st->hook_state, static_cast<double>(st->aim_pos.x),
                static_cast<double>(st->aim_pos.y), static_cast<double>(st->aim_pos.z));
  out.cat(buf.data());
  return true;
}

std::span<const app::FeatureVerb> HsStoreFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{app::feature_verb("hsstore", &HsStoreFeature::remote_hsstore)};
  return kVerbs;
}

}  // namespace gz::features
