#include "features/link/hsstore.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <span>

#include "app/lang.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/osk.hpp"
#include "core/string.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/hookshot.hpp"
#include "game/hss_native_predictor.hpp"
#include "game/hss_aim_stability.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "game/pouch.hpp"
#include "platform/fs.hpp"
#include "platform/input.hpp"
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
// always: a shot that ends with Link climbing a net leaves it clear too); +0xAC the spot the shot
// aimed at. On 1.0.0, inspect the idle weapon and its controller every frame. Shot history is
// only the fallback for builds with no controller layout.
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
constexpr u8 kFlyingOut = 2;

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

}  // namespace

constinit HsStoreFeature g_hsstore{};

int HsStoreFeature::have() const noexcept {
  bool known = false, uncertain = false;
  for (const Track& t : track_) {
    if (t.have() > 0)
      return 1;
    known |= t.have() == 0;
    uncertain |= t.storage.state == game::HookshotStorage::Unknown;
  }
  return known && !uncertain ? 0 : -1;
}

bool HsStoreFeature::storage_held(u32 weapon_key) const noexcept {
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    if (game::kHookshotWeapons[i].key == weapon_key)
      return track_[i].have() > 0;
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

void HsStoreFeature::set_force(Force mode) noexcept {
  if ((mode == Force::Hit && !force_available()) || (mode == Force::Load && !set_storage_available()))
    mode = Force::Off;
  force_ = mode;
  for (auto& w : track_)
    w.load.reset();
}

void HsStoreFeature::sync_storage_state(u32 weapon_key, bool stored, bool preserve_accuracy) noexcept {
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    if (game::kHookshotWeapons[i].key != weapon_key)
      continue;
    if (!preserve_accuracy) accuracy_abort(i, "external_restore");
    retained_[i].reset(); // explicit restore or new synthetic storage
    Track& w = track_[i];
    w = {};
    w.rec = weapon_record(weapon_key);
    if (stored && w.rec) {
      w.storage = game::read_hookshot_storage(game::active_env(), w.rec, true);
      // A moved point needs a physics update before its contacts are valid.
      w.storage.contact.reset();
      w.storage.hookable.reset();
      if (const auto gd = game::active_gamedata();
          w.have() == 1 && gd && (gd->game_paused() || gd->game_pausing()))
        w.contact_refresh = ContactRefresh::Paused;
    }
    break;
  }
}

Result<void, game::HookshotError> HsStoreFeature::set_storage_at(Vec3 pos, std::optional<u32> weapon_key) noexcept {
  const auto& env = game::active_env();
  GZ_TRY(key, game::set_hookshot_storage_at(env, pos, weapon_key));
  sync_storage_state(key, true);
  auto& w = track_[key == game::kLongshotKey ? 0 : 1];
  if (w.contact_refresh == ContactRefresh::Paused) {
    if (const auto refreshed = game::refresh_paused_hookshot_contacts(env, key, pos)) {
      w.storage = *refreshed;
      w.contact_refresh = ContactRefresh::Live;
    }
  }
  capsule_overlay_dirty_ = true;
  return {};
}

namespace {

// Keep the saved list in .bss, outside the polymorphic feature object.
constinit HssPoints g_hss_editor_points{};
constexpr auto kHssPointsPath = platform::sd_path<"hss-points.bin">();
constexpr u32 kHssSaveDelay = 30;

constexpr std::array<std::string_view, 3> kPointActions = {"create", "rename", "delete"};
constexpr std::array<std::string_view, 4> kPushLabels = {"forward", "backward", "left", "right"};

f32& hss_axis(Vec3& pos, usize axis) noexcept {
  return axis == 0 ? pos.x : axis == 1 ? pos.y : pos.z;
}

}  // namespace

std::optional<HsStoreFeature::EditorStorage> HsStoreFeature::editor_held_storage() const noexcept {
  const auto& env = game::active_env();
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    const u32 key = game::kHookshotWeapons[i].key;
    const auto live = game::read_hookshot_storage(env, weapon_record(key), false, false, storage_continuity(i));
    if (live.state == game::HookshotStorage::Held && live.pos)
      return EditorStorage{key, *live.pos};
  }
  return std::nullopt;
}

HssPoint* HsStoreFeature::editor_selected() noexcept {
  return editor_selection_ < g_hss_editor_points.size() ? &g_hss_editor_points[editor_selection_] : nullptr;
}

std::optional<Vec3> HsStoreFeature::editor_coordinates() const noexcept {
  if (editor_selection_ < g_hss_editor_points.size())
    return g_hss_editor_points[editor_selection_].pos;
  if (const auto held = editor_held_storage())
    return held->pos;
  return std::nullopt;
}

bool HsStoreFeature::editor_load_points() noexcept {
  if (editor_loaded_)
    return true;
  auto& fs = platform::sd_fs();
  if (!fs.is_mounted())
    return false;
  HssPointsFile file{};
  const auto size = fs.read_file(kHssPointsPath, file);
  if (!size && size.error() == platform::FsError::NotFound) {
    editor_loaded_ = true;
    return true;
  }
  if (!size || *size > file.size() || !decode_hss_points(std::span{file}.first(*size), g_hss_editor_points))
    return false;
  editor_loaded_ = true;
  return true;
}

void HsStoreFeature::editor_mark_changed() noexcept {
  editor_dirty_ = true;
  editor_save_ticks_ = 0;
}

void HsStoreFeature::editor_frame(bool menu_open) noexcept {
  if (!editor_dirty_)
    return;
  const bool editing_here = menu_open && app::menu_system().current_page() == editor_page_;
  if (++editor_save_ticks_ < kHssSaveDelay && (editing_here || editor_save_failed_))
    return;
  editor_save_ticks_ = 0;
  auto& fs = platform::sd_fs();
  if (!fs.is_mounted())
    return;
  HssPointsFile file{};
  const usize size = encode_hss_points(g_hss_editor_points, file);
  (void)fs.create_dir(platform::kSdDir);
  if (fs.write_file(kHssPointsPath, std::span{file}.first(size))) {
    editor_dirty_ = editor_save_failed_ = false;
  } else {
    if (!editor_save_failed_)
      render::post_notice("could not save HSS points");
    editor_save_failed_ = true;
  }
}

bool HsStoreFeature::editor_apply(Vec3 pos) noexcept {
  if (!pos.bounded(game::kMaxWorldCoord)) {
    render::post_notice("HSS point is out of range");
    return false;
  }
  const auto held = editor_held_storage();
  const auto result = set_storage_at(pos, held ? std::optional{held->key} : std::nullopt);
  if (!result) {
    render::post_notice(game::hookshot_error_str(result.error()));
    return false;
  }
  return true;
}

void HsStoreFeature::editor_point_action() noexcept {
  if (!editor_load_points()) {
    render::post_notice("could not read HSS points");
    return;
  }
  if (editor_action_ == EditorPointAction::Rename) {
    editor_rename();
    return;
  }
  if (editor_action_ == EditorPointAction::Delete) {
    if (!editor_selected())
      return;
    if (!editor_confirm_delete_) {
      editor_confirm_delete_ = true;
      return;
    }
    for (usize i = editor_selection_; i + 1 < g_hss_editor_points.size(); ++i)
      g_hss_editor_points[i] = g_hss_editor_points[i + 1];
    g_hss_editor_points.pop_back();
    if (editor_selection_ && editor_selection_ == g_hss_editor_points.size())
      --editor_selection_;
    editor_confirm_delete_ = false;
    editor_mark_changed();
    return;
  }

  const auto held = editor_held_storage();
  (void)editor_create_point(held ? held->pos : Vec3{});
}

bool HsStoreFeature::editor_create_point(Vec3 pos) noexcept {
  if (g_hss_editor_points.full()) {
    render::post_notice("HSS points are full. Delete one first.");
    return false;
  }
  HssPoint point{.pos = pos};
  for (usize n = 1; n <= kHssPointsMax; ++n) {
    point.name.clear();
    point.name.cat("Hook ", n);
    if (std::none_of(g_hss_editor_points.begin(), g_hss_editor_points.end(),
                     [&](const HssPoint& other) { return other.name.view() == point.name.view(); }))
      break;
  }
  if (!g_hss_editor_points.push_back(point))
    return false;
  editor_selection_ = g_hss_editor_points.size() - 1;
  editor_mark_changed();
  return true;
}

void HsStoreFeature::editor_create_at_current_point() noexcept {
  if (!editor_load_points()) {
    render::post_notice("could not read HSS points");
    return;
  }
  if (editor_create_point(editor_coordinates().value_or(Vec3{})))
    render::post_noticef("saved HSS point %s", editor_selected()->name.c_str());
}

void HsStoreFeature::editor_set_at_link() noexcept {
  if (!editor_load_points()) {
    render::post_notice("could not read HSS points");
    return;
  }
  const auto link = game::link_actor();
  const auto pos = link ? game::active_env().read_opt<Vec3>(link + game::off::kActorPos) : std::nullopt;
  if (!pos || !pos->bounded(game::kMaxWorldCoord)) {
    render::post_notice("Link's coordinates are unavailable");
    return;
  }
  if (!editor_selected() && !editor_create_point(*pos))
    return;
  if (editor_update_point(*pos))
    render::post_noticef("%s set at Link's coordinates", editor_selected()->name.c_str());
}

void HsStoreFeature::editor_change_step(int direction) noexcept {
  editor_exponent_ = std::clamp(editor_exponent_ + direction, kHssStepMin, kHssStepMax);
}

void HsStoreFeature::editor_hotkeys(platform::InputArbitrator& arb) noexcept {
  if (!set_storage_available())
    return;
  using app::Command;
  const auto& binds = app::binds();
  // Keep R visible to the item wheel. Keep masking the push chord if A is
  // released before the D-pad after using a longer point or step shortcut.
  for (const auto cmd : app::kHssEditorCommands)
    if (binds.held(cmd))
      arb.hide_from_game |= binds.mask(cmd) & ~platform::btn::R;

  constexpr std::array moves = {
      std::pair{Command::HssPushForward, HssPushDirection::Forward},
      std::pair{Command::HssPushBackward, HssPushDirection::Backward},
      std::pair{Command::HssPushLeft, HssPushDirection::Left},
      std::pair{Command::HssPushRight, HssPushDirection::Right},
  };
  for (const auto& [cmd, direction] : moves) {
    if (binds.triggered(cmd)) {
      editor_push(direction);
      return;
    }
  }
  if (binds.triggered(Command::HssCreatePointHere)) {
    editor_create_at_current_point();
  } else if (binds.triggered(Command::HssSetPointAtLink)) {
    editor_set_at_link();
  } else if (binds.triggered(Command::HssDecreaseStep) || binds.triggered(Command::HssIncreaseStep)) {
    editor_change_step(binds.triggered(Command::HssDecreaseStep) ? -1 : 1);
    render::post_noticef("HSS step 1*10^%d m", editor_exponent_);
  }
}

void HsStoreFeature::editor_rename() noexcept {
  const auto* point = editor_selected();
  if (!point)
    return;
  const usize selection = editor_selection_;
  app::ui::open_text_input("rename HSS point", point->name.view(), kHssPointNameMax,
                            app::core_settings().system_keyboard, [this, selection]() noexcept {
    const auto name = app::ui::osk().text();
    if (selection >= g_hss_editor_points.size() || !hss_point_name_valid(name))
      return;
    auto& chosen = g_hss_editor_points[selection];
    if (chosen.name.view() != name) {
      chosen.name.assign(name);
      editor_mark_changed();
    }
  });
}

bool HsStoreFeature::editor_update_point(Vec3 pos) noexcept {
  // The named point remains editable while its live controller is unavailable.
  if (auto* point = editor_selected(); point && pos.bounded(game::kMaxWorldCoord)) {
    point->pos = pos;
    editor_mark_changed();
  }
  return editor_apply(pos);
}

void HsStoreFeature::editor_change_coordinate(usize axis, int direction) noexcept {
  auto pos = editor_coordinates();
  if (!pos) {
    render::post_notice("hold HSS or select a saved point first");
    return;
  }
  f32& value = hss_axis(*pos, axis);
  const f32 next = static_cast<f32>(value + direction * hss_editor_step(editor_exponent_));
  if (next != value) {
    value = next;
    editor_update_point(*pos);
  }
}

void HsStoreFeature::editor_push(HssPushDirection direction) noexcept {
  // A gameplay shortcut may be used before opening the editor this session.
  if (!editor_load_points()) {
    render::post_notice("could not read HSS points");
    return;
  }
  const auto pos = editor_coordinates();
  const auto facing = game::link_facing();
  if (!pos || !facing) {
    render::post_notice("HSS point or Link's facing is unavailable");
    return;
  }
  const auto next = hss_editor_push(*pos, facing->fx, facing->fz,
                                    hss_editor_step(editor_exponent_), direction);
  if (!next) {
    render::post_notice("cannot push HSS in this direction");
    return;
  }
  if (next->x != pos->x || next->z != pos->z)
    editor_update_point(*next);
}

void HsStoreFeature::build_editor(app::MenuBuilder& menu) noexcept {
  editor_page_ = menu.page_id();
  menu.on_enter([this]() noexcept {
    editor_action_ = EditorPointAction::Create;
    editor_confirm_delete_ = false;
    if (!editor_load_points())
      render::post_notice("could not read HSS points");
  });
  menu.dynamic_value("point", [this](StringSink& out) noexcept {
    const auto label = editor_confirm_delete_ ? app::tr("Are you sure you want to delete?") :
        app::tr(kPointActions[std::to_underlying(editor_action_)]);
    out.cat("< ", label, " >");
  }, true, [this]() noexcept { editor_point_action(); }, [this](int direction) noexcept {
    constexpr int count = static_cast<int>(kPointActions.size());
    const int current = std::to_underlying(editor_action_);
    editor_action_ = static_cast<EditorPointAction>((current + direction + count) % count);
    editor_confirm_delete_ = false;
  }).activate_on_press().on_move([this](int) noexcept {
    editor_confirm_delete_ = false;
    return false;
  }).hint("d-left/right: create, rename or delete a saved point, L: confirm the action");

  menu.dynamic_value("", [this](StringSink& out) noexcept {
    const auto* point = editor_selected();
    out.cat("< ", point ? point->name.view() : app::tr("no saved HSS points"), " >");
  }, true, [this]() noexcept {
    if (const auto* point = editor_selected())
      (void)editor_apply(point->pos);
  }, [this](int dir) noexcept {
    const usize count = g_hss_editor_points.size();
    if (count)
      editor_selection_ = (editor_selection_ + (dir < 0 ? count - 1 : 1)) % count;
  }).activate_on_press().hint("d-left/right: browse saved points, L: set HSS");

  constexpr std::array<std::string_view, 3> axes = {"x", "y", "z"};
  for (usize axis = 0; axis < axes.size(); ++axis)
    menu.dynamic_value(axes[axis], [this, axis](StringSink& out) noexcept {
      auto pos = editor_coordinates().value_or(Vec3{});
      char value[24]{};
      std::snprintf(value, sizeof(value), "%.9g", static_cast<double>(hss_axis(pos, axis)));
      out.cat("< ", std::string_view{value}, " >");
    }, true, {}, [this, axis](int dir) noexcept { editor_change_coordinate(axis, dir); })
      .activate_on_press()
      .hint("d-left/right: move the HSS point by one step and update the saved point");

  for (usize i = 0; i < kPushLabels.size(); ++i) {
    menu.buttons(kPushLabels[i], 1, [this, i](int) noexcept {
      editor_push(static_cast<HssPushDirection>(i));
    }, [i](StringSink& out) noexcept {
      const auto label = app::tr("push");
      if (i == 0) {
        out.cat(label, ":  ");
      } else {
        for (usize c = 0; c < label.size() + 3; ++c)
          out.push_back(' ');
      }
      const auto direction = app::tr(kPushLabels[i]);
      if (!direction.empty()) {
        const char first = direction.front();
        out.cat(first >= 'a' && first <= 'z' ? static_cast<char>(first - ('a' - 'A')) : first,
                sv_slice(direction, 1));
      }
    }).grid().hint("L: push one step relative to Link's facing").log_label("");
  }
  menu.dynamic_value("step", [this](StringSink& out) noexcept {
    out.cat("< 1*10^", editor_exponent_, " >");
  }, true, {}, [this](int dir) noexcept {
    editor_change_step(dir);
  }).activate_on_press().hint("d-left/right: adjust the step exponent (-10 to 3)");

  menu.action("set HSS at Link's coordinates", [this]() noexcept { editor_set_at_link(); })
      .hint("L: set the selected point and live HSS at Link's feet, or create a point if the list is empty");
  menu.back();
}

std::optional<HookshotState> HsStoreFeature::read_state() const noexcept {
  const int h = have();
  if (h < 0)
    return std::nullopt;
  HookshotState hs{};
  hs.stored = h > 0;
  bool found = false;
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    if (const uptr rec = weapon_record(game::kHookshotWeapons[i].key)) {
      const bool active = u8_at(rec + kRecActive) != 0;
      if (found && !active && track_[i].have() != 1)
        continue;
      found = true;
      hs.active = active;
      hs.hook_state = u8_at(rec + kRecState);
      hs.aim_pos = vec_at(rec + kRecTarget);
      if (active)
        break;
    }
  }
  return hs;
}

namespace {
const char* accuracy_contact(const game::HookshotStorage& s) noexcept {
  return !s.contact ? "unknown" : !*s.contact ? "no" :
      !s.hookable ? "unknown" : *s.hookable ? "hookable" : "clank";
}
const char* accuracy_prediction(game::HssAimContact c) noexcept {
  switch (game::hss_ordered_aim_nominal(c)) {
    case game::HssAimContact::Hookable: return "hookable";
    case game::HssAimContact::Clank: return "clank";
    case game::HssAimContact::Miss: return "no";
    default: return "unknown";
  }
}
const char* accuracy_confidence(game::HssAimContact c,u8 boundary) noexcept {
  if (game::hss_ordered_aim_nominal(c)==game::HssAimContact::Unknown) return "unavailable";
  if (boundary) return "mixed";
  if (game::hss_sampled_aim(c)) return "7/7";
  if (game::hss_uncertain_nominal(c)!=game::HssAimContact::Unknown) return "uncertain";
  return "strong";
}
}

void HsStoreFeature::set_accuracy_logging(bool enabled) noexcept {
  if (enabled==log_accuracy) return;
  for (usize i=0;i<accuracy_.size();++i) accuracy_abort(i,"logging_toggled");
  accuracy_release_={};
  accuracy_last_completed_=0;
  log_accuracy=enabled;
  platform::log_printf("HSS accuracy: %s",enabled?"ENABLED":"DISABLED");
}

void HsStoreFeature::accuracy_abort(usize i,const char* reason) noexcept {
  auto& a=accuracy_[i];
  if (a.id)
    platform::log_printf("HSS accuracy: ABORT id=%u reason=%s",unsigned(a.id),reason);
  a={};
}

void HsStoreFeature::accuracy_start(usize i,uptr rec,bool carried) noexcept {
  auto& a=accuracy_[i];
  if (a.rec!=rec || a.id) accuracy_abort(i,"new_shot");
  a.rec=rec;
  a.id=++accuracy_next_id_;
  a.first_path=0;
  accuracy_last_completed_=0; // never mark an older shot by accident
  const Track& w=track_[i];
  const char* held=carried?"carried":w.have()==1?"yes":w.have()==0?"no":"unknown";
  const auto map=game::current_map();
  const char* mode=force_==Force::Hit?"hit":force_==Force::Load?"load":"manual";
  platform::log_printf("HSS accuracy: START id=%u previous=%u weapon=%s mode=%s held=%s contact=%s statusShown=%u predictorShown=%u frame=%u history=%u",
      unsigned(a.id),unsigned(a.previous),game::kHookshotWeapons[i].name,mode,held,
      w.have()==1?accuracy_contact(w.storage):"unknown",unsigned(show_status),unsigned(show_predictor),unsigned(game::frame_counter()),unsigned(accuracy_release_history_[i]));
  platform::log_printf("HSS accuracy: HUD id=%u held=%s contact=%s",unsigned(a.id),
      accuracy_display_held_,accuracy_display_contact_);
  platform::log_printf("HSS accuracy: MAP id=%u map=%.*s",unsigned(a.id),int(map.view().size()),map.view().data());
  if (w.have()==1 && w.storage.pos) {
    const Vec3 p=*w.storage.pos;
    platform::log_printf("HSS accuracy: HELD id=%u pos=%.5f,%.5f,%.5f",unsigned(a.id),double(p.x),double(p.y),double(p.z));
  }
  if (const auto& pre=accuracy_release_[i]) {
    platform::log_printf("HSS accuracy: PREDICT id=%u contact=%s confidence=%s boundary=%u frame=%u pos=%.5f,%.5f,%.5f",
        unsigned(a.id),accuracy_prediction(pre->outcome),accuracy_confidence(pre->outcome,pre->boundary),
        unsigned(pre->boundary),unsigned(pre->frame),double(pre->point.x),double(pre->point.y),double(pre->point.z));
  } else {
    platform::log_printf("HSS accuracy: PREDICT id=%u contact=unavailable confidence=unavailable",unsigned(a.id));
  }
}

void HsStoreFeature::accuracy_finish(usize i) noexcept {
  auto& a=accuracy_[i];
  const auto& w=track_[i];
  const char* path=a.first_path==3?"direct_pull":a.first_path==kFlyingOut?"normal_flight":"inconclusive";
  const char* held=w.have()==1?"yes":w.have()==0?"no":"unknown";
  platform::log_printf("HSS accuracy: END id=%u path=%s held=%s contact=%s frame=%u",
      unsigned(a.id),path,held,w.have()==1?accuracy_contact(w.storage):"unknown",unsigned(game::frame_counter()));
  if (w.have()==1 && w.storage.pos) {
    const Vec3 p=*w.storage.pos;
    platform::log_printf("HSS accuracy: STORED id=%u pos=%.5f,%.5f,%.5f",unsigned(a.id),double(p.x),double(p.y),double(p.z));
  }
  a.previous=a.id;
  accuracy_last_completed_=a.id;
  a.id=0;
}

void HsStoreFeature::accuracy_mark(const char* outcome) noexcept {
  if (!log_accuracy || !accuracy_last_completed_) {
    render::post_notice("no completed accuracy shot");
    return;
  }
  platform::log_printf("HSS accuracy: OBSERVED id=%u contact=%s",unsigned(accuracy_last_completed_),outcome);
  render::post_noticef("accuracy shot %u: %s",unsigned(accuracy_last_completed_),outcome);
}

void HsStoreFeature::weapon_frame(usize i) noexcept {
  Track& w = track_[i];
  const char* name = game::kHookshotWeapons[i].name;
  const u32 key = game::kHookshotWeapons[i].key;
  const uptr rec = weapon_record(key);
  if (rec != w.rec) {
    accuracy_abort(i, "record_changed");
    w = {};
  }
  if (!rec)
    return;
  const int previous = w.have();
  const auto previous_contact = w.storage.contact;
  const auto previous_hookable = w.storage.hookable;
  w.rec = rec;
  const auto& env = game::active_env();
  if (w.load && (w.load->rec != rec || w.load->link != game::link_actor() ||
                 w.load->scene != game::current_scene(env)))
    w.load.reset();
  // One guarded sample for the shot edges. A failed read must not look like
  // the end of a shot and trigger a pending Load HSS write.
  const auto sample = env.read_opt<std::array<u8, kRecReady - kRecActive + 1>>(rec + kRecActive);
  if (!sample) {
    accuracy_abort(i, "read_failed");
    w = {};
    w.rec = rec;
    w.storage.state = game::HookshotStorage::Unknown;
    return;
  }
  const bool active = (*sample)[0] != 0;
  const u8 state = (*sample)[kRecState - kRecActive];
  bool history = previous > 0;

  // Read the load flags only for an early interrupted shot or an existing
  // provisional Load HSS candidate. No new queries during ordinary aim.
  const bool early_load_end=w.shot_on && !active && state==0 &&
      (*sample)[kRecReady-kRecActive]==0 && (w.shot_states&~3u)==0 &&
      !w.shot_used && !w.shot_forced && !w.load;
  std::optional<bool> loading_banc,loading_save;
  if (env.build->revision==65536 && (early_load_end || w.pending_load_storage)) {
    if (const auto gd=game::active_gamedata()) {
      loading_banc=gd->get_bool(game::field::kIsLoadingBanc.hash);
      loading_save=gd->get_bool(murmur3("System_IsSaveLoading"));
    }
  }

  if (active && !w.last_active) {  // a shot starts
    const bool potentially_carried=carried_storage(i);
    if (log_accuracy) accuracy_start(i,rec,potentially_carried);
    if (potentially_carried)
      platform::log_printf("HSS carry: %s shot; discard retained geometry, skip forced setup",name);
    retained_[i].reset();
    w.pending_load_storage.reset();
    w.shot_on = true;
    w.shot_used = previous > 0;
    w.shot_forced = false;
    w.shot_states = 0;
    w.shot_frames = 0;
    if (force_ == Force::Load && previous == 0 && !potentially_carried && set_storage_available()) {
      // Take the actor's feet at the shot edge, before any pull, never the hand or aimed point.
      const uptr link = game::link_actor();
      const auto feet = link ? env.read_opt<Vec3>(link + game::off::kActorPos) : std::nullopt;
      const uptr scene = game::current_scene(env);
      if (feet && feet->bounded(game::kMaxWorldCoord) && scene)
        w.load = LoadShot{*feet, link, rec, scene};
      else
        render::post_notice("load HSS failed (no player position)");
    }
    if (force_ == Force::Hit && previous == 0 && !potentially_carried && state == 0) {
      w.shot_forced = medium_hit();
      if (!w.shot_forced)
        platform::log_printf("hs storage: couldn't write the hit (no hit component)");
    }
  }
  if (w.shot_on) {
    if (w.load)
      w.load->extending = active && state == kFlyingOut;
    // A regular flight can later hook something too. Only a pull before any
    // outward flight confirms that the stored shot went straight to a pull.
    if (w.shot_used && w.shot_states <= 1u && show_status) {
      if (state == 3)
        render::post_notice("HSS: direct pull", render::HssFrame::kGreen);
      else if (state == kFlyingOut)
        render::post_notice("HSS: normal flight", render::HssFrame::kAmber);
    }
    if (log_accuracy && accuracy_[i].id && !accuracy_[i].first_path &&
        (state>=kFlyingOut))
      accuracy_[i].first_path=state;
    w.shot_states = static_cast<u8>(w.shot_states | (1u << (state & 7u)));
    ++w.shot_frames;
    if (!active) {
      if (w.shot_used) {
        platform::log_printf("hs storage: %s result: %s", name,
                             (w.shot_states & 4u) ? "normal flight" :
                             (w.shot_states & 8u) ? "direct pull" : "inconclusive");
      }
      history = w.shot_states == 1;
      if (log_aim)
        platform::log_printf("hs storage: %s shot (%s%s): %d frames, hook states%s%s%s%s", name,
                           w.shot_used ? "used storage" : "fresh", w.shot_forced ? ", hit" : "", w.shot_frames,
                           (w.shot_states & 1u) ? " 0" : "", (w.shot_states & 4u) ? " 2 (flew)" : "",
                           (w.shot_states & 8u) ? " 3 (pulled)" : "", (w.shot_states & 16u) ? " 4 (came back)" : "");
      w.shot_on = false;
      // In a legitimate two-frame save reload the early shot is stopped
      // before flight. It leaves the Bullet at Link's feet, enabled and
      // suppressed, ready=0. Its old velocity can survive until unpause.
      // Latch structural evidence only in the observed loading sequence.
      if (early_load_end && (loading_banc==true || loading_save==true)) {
        const uptr link=game::link_actor(),scene=game::current_scene(env);
        const auto feet=link?env.read_opt<Vec3>(link+game::off::kActorPos):std::nullopt;
        const auto candidate=game::read_hookshot_load_candidate(env,rec);
        if (link && scene && feet && feet->bounded(game::kMaxWorldCoord) && candidate &&
            dist_sq(candidate->pos,*feet)<=0.001f*0.001f) {
          w.pending_load_storage=PendingLoadStorage{*candidate,link,scene,0,loading_save==true};
        }
      }
      if (w.load) {
        // Applying while active would overwrite a live flight. Commit once on the
        // falling edge, to this weapon even if both hookshot records exist.
        const Vec3 feet = w.load->feet;
        w.load.reset();
        const auto result = game::set_hookshot_storage_at(env, feet, key);
        if (result) {
          sync_storage_state(*result, true, true);
          render::post_noticef("load HSS set  %.2f  %.2f  %.2f", feet.x, feet.y, feet.z);
          return;  // the record sample above predates the synthetic storage
        }
        const auto why = game::hookshot_error_str(result.error());
        platform::log_printf("hs storage: %s load failed: %.*s", name, static_cast<int>(why.size()), why.data());
        render::post_noticef("load HSS failed (%.*s)", static_cast<int>(why.size()), why.data());
      }
    }
  }
  // Keep the candidate separate from confirmed/carried storage. A load
  // must really occur, then both loading flags must be clear. Match fresh
  // controller identity and position throughout; never promote stale
  // velocity, a normal reload, a different point or a later shot.
  const game::HookshotStorageContinuity* continuity=storage_continuity(i);
  bool load_can_confirm=false;
  if (w.pending_load_storage) {
    auto& p=*w.pending_load_storage;
    if (loading_save==true) p.saw_save=true;
    const auto live=game::read_hookshot_load_candidate(env,rec);
    // Save flag followed the candidate by 13–14 frames in the real logs;
    // allow up to 120 updates to see it, then bound the entire handshake.
    if (++p.ticks>(p.saw_save?600u:120u) || active || state!=0 ||
        p.link!=game::link_actor() || p.scene!=game::current_scene(env) ||
        !live || live->rec!=p.continuity.rec || live->bullet!=p.continuity.bullet ||
        dist_sq(live->pos,p.continuity.pos)>0.001f*0.001f) {
      w.pending_load_storage.reset();
    } else if (p.saw_save && loading_save==false && loading_banc==false) {
      continuity=&p.continuity;
      load_can_confirm=true;
    }
  }
  w.storage = (active || state != 0) ? game::HookshotStorage{}
      : game::read_hookshot_storage(env, rec, history, false, continuity);
  const bool load_confirmed=load_can_confirm && w.storage.state==game::HookshotStorage::Held &&
      w.storage.pos && w.storage.bullet_identity==continuity->bullet &&
      dist_sq(*w.storage.pos,continuity->pos)<=0.001f*0.001f;
  if (w.pending_load_storage && w.storage.state==game::HookshotStorage::Empty)
    w.storage.state=game::HookshotStorage::Unknown;
  if (w.contact_refresh != ContactRefresh::Live) {
    if (w.have() != 1) {
      w.contact_refresh = ContactRefresh::Live;
    } else {
      const auto gd = game::active_gamedata();
      if (gd && (gd->game_paused() || gd->game_pausing())) {
        w.contact_refresh = ContactRefresh::Paused;
      } else {
        // Allow a gameplay update after the pause flags first clear.
        w.contact_refresh = w.contact_refresh == ContactRefresh::Paused
            ? ContactRefresh::Resuming : ContactRefresh::Live;
      }
      if (w.contact_refresh != ContactRefresh::Live) {
        w.storage.contact.reset();
        w.storage.hookable.reset();
      }
    }
  }
  if (load_confirmed)
    platform::log_printf("HSS load: %s confirmed after save reload at %.5f %.5f %.5f",name,
        double(w.storage.pos->x),double(w.storage.pos->y),double(w.storage.pos->z));
  if (log_contact && w.storage.contact.value_or(false) && w.storage.pos) {
    if (!w.traced_contact || (*w.traced_contact - *w.storage.pos).len_sq() > 0.01f) {
      const Vec3 p = *w.storage.pos;
      platform::log_printf("HSS live: BEGIN %s at %.3f %.3f %.3f", name,
                           double(p.x), double(p.y), double(p.z));
      (void)game::read_hookshot_storage(env, rec, history, true, continuity);
      platform::log_printf("HSS live: END");
      w.traced_contact = p;
    }
  } else {
    w.traced_contact.reset();
  }
  const int current = w.have();
  if (current != previous && previous >= 0 && current >= 0) {
    if (current) {
      const Vec3 t = w.storage.pos ? *w.storage.pos : vec_at(rec + kRecTarget);
      platform::log_printf("hs storage: %s on at %.2f, %.2f, %.2f", name, static_cast<double>(t.x),
                           static_cast<double>(t.y), static_cast<double>(t.z));
      render::post_notice("hookshot storage");
    } else {
      platform::log_printf("hs storage: %s off (%s)", name, active ? "a shot used it" : "cleared");
    }
  }
  // Record only contact transitions, not a stream of stationary samples.
  if (current == 1 && (previous != 1 || previous_contact != w.storage.contact ||
                       previous_hookable != w.storage.hookable)) {
    const char* contact = !w.storage.contact ? "unknown" :
        !*w.storage.contact ? "no" : !w.storage.hookable ? "unknown" :
        *w.storage.hookable ? "hookable" : "clank";
    platform::log_printf("HSS contact: %s %s", name, contact);
  }
  // Do not invalidate the candidate pointer until all reads above finish.
  // update_retained_storage publishes the genuine confirmed identity next.
  if (load_confirmed) w.pending_load_storage.reset();
  w.last_active = active;
}

// Preserve a confirmed world-space point and exact native capsule by value.
// Replacing a scene can invalidate the controller without consuming HSS.
// Do not turn that absence into a confirmed new hit or reuse old contacts.
void HsStoreFeature::update_retained_storage() noexcept {
  const auto& env=game::active_env();
  if (!env) { retained_={}; return; }
  if (!retained_[0] && !retained_[1] && have()!=1) return;
  const auto gd=game::active_gamedata();
  const bool loading=gd && gd->get_bool(game::field::kIsLoadingBanc.hash).value_or(false);
  const bool loading_save=gd && gd->get_bool(murmur3("System_IsSaveLoading")).value_or(false);
  if (loading_save) { retained_={}; return; }
  const uptr scene=game::current_scene(env), link=game::link_actor();
  if (!link && !loading) {
    if (++storage_no_link_frames_>=180u) { retained_={}; return; }
  } else storage_no_link_frames_=0;
  const auto map=game::current_map();
  for (usize i=0;i<track_.size();++i) {
    auto& saved=retained_[i];
    const auto& w=track_[i];
    if (w.last_active) { saved.reset(); continue; }
    if (saved && !saved->crossed &&
        (loading || (scene && saved->origin_scene && scene!=saved->origin_scene) ||
         (!map.empty() && !saved->origin_map.empty() && map.view()!=saved->origin_map.view()))) {
      saved->crossed=true;
      platform::log_printf("HSS carry: %s area change from %s to %s",game::kHookshotWeapons[i].name,
                          saved->origin_map.c_str(),map.c_str());
    }
    if (w.have()==1 && w.storage.pos && w.storage.pos->bounded(game::kMaxWorldCoord)) {
      const Vec3 pos=*w.storage.pos;
      if (!saved) {
        saved=RetainedStorage{.pos=pos,.origin_scene=scene,.origin_map=map};
      } else if (dist_sq(saved->pos,pos)>0.001f*0.001f) {
        // Never attach an old capsule to a different newly confirmed point.
        saved->pos=pos;
        saved->capsule.reset();
      }
      saved->continuity={w.rec,w.storage.bullet_identity,pos};
      saved->missing_frames=0;
      if (!saved->capsule || show_hookshot_hitbox)
        if (const auto c=game::read_hookshot_body(env,game::kHookshotWeapons[i].key,storage_continuity(i));
            c && c->stored && dist_sq(c->a,pos)<=0.001f*0.001f)
          saved->capsule=*c;
    } else if (saved && !saved->crossed && ++saved->missing_frames>=180u) {
      // Brief grace for record teardown before the new map appears. A
      // same-area loss that never becomes a transition expires normally.
      saved.reset();
    }
  }
}

// Snapshot while confirmed storage is held, through any loss of the
// live detector (including unloaded records) and through the next shot.
// This is deliberately observational: the cached position is diagnostic
// only, never evidence used by the HUD or storage manipulation.
void HsStoreFeature::trace_storage_transition() noexcept {
  const auto& env=game::active_env();
  if (!log_transitions || !env || !env.build->hs_vt_bullet) {
    transition_trace_={};
    return;
  }
  if (!transition_trace_[0].armed && !transition_trace_[1].armed &&
      track_[0].have()!=1 && track_[1].have()!=1) return;
  const uptr scene=game::current_scene(env), link=game::link_actor();
  const auto map=game::current_map();
  const auto feet=link?env.read_opt<Vec3>(link+game::off::kActorPos):std::nullopt;
  const u32 frame=game::frame_counter();
  auto val=[](const auto& x) -> long long {return x?static_cast<long long>(*x):-1LL;};
  auto ptr=[](uptr x) {return static_cast<unsigned long long>(x);};
  for (usize i=0;i<track_.size();++i) {
    auto& t=transition_trace_[i];
    const auto& w=track_[i];
    const int held=w.have();
    if (!t.armed && held!=1) continue;
    const bool first=!t.armed;
    t.armed=true;
    const auto p=game::read_hookshot_storage_probe(env,game::kHookshotWeapons[i].key);
    const auto& s=p.signals;
    const bool area=!first && (scene!=t.scene || link!=t.link || t.map.view()!=map.view());
    const bool shot_begin=s.active.value_or(0)!=0 && !t.shot_seen;
    if (shot_begin) t.shot_seen=true;
    const bool shot_end=t.shot_seen && s.active && !*s.active;
    const bool changed=!t.previous || *t.previous!=s || held!=t.previous_have ||
        w.storage.contact!=t.contact || w.storage.hookable!=t.hookable;
    const bool reset=shot_end && held!=1;
    // Log edges immediately, plus bounded heartbeats. This is enough to
    // compare stable before/after states without dumping every idle frame.
    const char* event=first?"ARM":shot_begin?"SHOT-BEGIN":shot_end?"SHOT-END":
        area?"AREA":held!=t.previous_have?"STATUS":changed?"SIGNALS":
        ++t.ticks>=(held==1?120u:300u)?"PERIODIC":nullptr;
    if (event) {
      const char* name=game::kHookshotWeapons[i].name;
      platform::log_printf("HSS transition: %s %s frame=%u map=%s prevMap=%s scene=%llx prevScene=%llx link=%llx prevLink=%llx have=%d prevHave=%d contact=%lld hookable=%lld",
          name,event,unsigned(frame),map.c_str(),t.map.c_str(),ptr(scene),ptr(t.scene),ptr(link),ptr(t.link),held,t.previous_have,val(w.storage.contact),val(w.storage.hookable));
      platform::log_printf("HSS transition: record presence=%u rec=%llx active=%lld ready=%lld state=%lld flags=%lld storageBit=%d recMode=%lld phase=%lld",
          unsigned(s.presence),ptr(s.rec),val(s.active),val(s.ready),val(s.state),val(s.flags),
          s.flags?int((*s.flags&0x20u)!=0):-1,val(s.rec_mode),val(s.rec_phase));
      platform::log_printf("HSS transition: controller hook=%llx component=%llx compState=%lld cachedFlags=%lld cachedReady=%lld bullet=%llx body=%llx set=%llx enabled=%lld mode=%lld suppressed=%lld zeroVelocity=%lld",
          ptr(s.hook),ptr(s.component),val(s.component_state),val(s.cached_flags),val(s.cached_ready),ptr(s.bullet),ptr(s.body),ptr(s.contact_set),val(s.enabled),val(s.mode),val(s.suppressed),val(s.zero_velocity));
      platform::log_printf("HSS transition: bodyFlagsValid=%u bodyFlags=%llx pendingMaskValid=%u pendingMask=%llx pendingValue=%lld",
          unsigned(p.body_flags.has_value()),ptr(p.body_flags.value_or(0)),unsigned(p.pending_mask.has_value()),ptr(p.pending_mask.value_or(0)),val(p.pending_value));
      auto pos=[](const char* field,const std::optional<Vec3>& v) {
        if (v) platform::log_printf("HSS transition: %s %.5f %.5f %.5f",field,double(v->x),double(v->y),double(v->z));
        else platform::log_printf("HSS transition: %s unavailable",field);
      };
      pos("last-confirmed",t.last_confirmed);
      pos("detected-pos",held==1?w.storage.pos:std::nullopt);
      pos("link-pos",feet); pos("record-start",p.start); pos("record-target",p.target);
      pos("cached-target",p.cached_target); pos("hook-pos",p.hook_pos);
      pos("bullet-pos",p.bullet_pos); pos("velocity",p.velocity);
      t.ticks=0;
    }
    if (held==1 && w.storage.pos) t.last_confirmed=w.storage.pos;
    if (reset) {t={}; continue;}
    if (shot_end) t.shot_seen=false;
    t.previous=s; t.previous_have=held; t.scene=scene; t.link=link; t.map=map;
    t.contact=w.storage.contact; t.hookable=w.storage.hookable;
  }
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

void HsStoreFeature::trace_aim_frame(const AimFrame& f, const char* phase,
                                        std::optional<usize> only, bool pre_release) noexcept {
  if (!log_aim) return;
  platform::log_printf("HSS aim: BEGIN %s sampleFrame=%u hand=%d zr=%d action=%d weapon=%d lock=%d",
                       phase, unsigned(f.frame), f.link_state.hand, f.link_state.zr,
                       f.link_state.action, f.link_state.weapon, f.link_state.lock);
  platform::log_printf("HSS aim: item trigger held=%u",unsigned(f.aiming));
  if (f.feet)
    platform::log_printf("HSS aim: feet %.4f %.4f %.4f", double(f.feet->x), double(f.feet->y), double(f.feet->z));
  if (f.camera) {
    const auto& c = *f.camera;
    platform::log_printf("HSS aim: camera eye %.5f %.5f %.5f at %.5f %.5f %.5f",
                         c.eye[0], c.eye[1], c.eye[2], c.at[0], c.at[1], c.at[2]);
  } else {
    platform::log_printf("HSS aim: camera unavailable");
  }
  platform::log_printf("HSS aim: Link facing %.5f ground=%d", double(f.link_state.facing), f.link_state.ground);
  if (f.estimate)
    platform::log_printf("HSS aim: ESTIMATE %.5f %.5f %.5f",
                         double(f.estimate->x), double(f.estimate->y), double(f.estimate->z));
  if (f.estimate) {
    // Retain the historical field name for log replay. In the simplified
    // ordered HUD this is the confidence-aware internal prediction.
    platform::log_printf("HSS aim: displayed prediction=%s", game::hss_aim_contact_name(f.prediction));
    if (f.boundary_mask)
      platform::log_printf("HSS aim: boundary mask=%u",unsigned(f.boundary_mask));
  }
  // Compare the old estimator on the *same* pose, not on a different
  // shot or map. Only at release; no extra collision queries.
  if (pre_release && f.estimate && f.feet &&
      f.camera && f.weapon_l && f.weapon_r) {
    const auto old=game::estimate_hookshot_storage_point(*f.feet,*f.camera,*f.weapon_l,&*f.weapon_r);
    if (old)
      platform::log_printf("HSS aim: BASELINE %.5f %.5f %.5f",
                           double(old->x),double(old->y),double(old->z));
  }
  const auto log_bone = [](const char* name, const std::optional<std::array<f32, 12>>& matrix) noexcept {
    if (!matrix) {
      platform::log_printf("HSS aim: bone %s unavailable", name);
      return;
    }
    const auto& m = *matrix;
    for (usize i = 0; i < 3; ++i)
      platform::log_printf("HSS aim: bone %s row%u %.6f %.6f %.6f %.6f", name, unsigned(i),
                           double(m[4*i]), double(m[4*i+1]), double(m[4*i+2]), double(m[4*i+3]));
  };
  log_bone("Weapon_R", f.weapon_r);
  log_bone("Weapon_L", f.weapon_l);
  for (usize i = 0; i < f.weapons.size(); ++i) {
    if (only && *only != i)
      continue;
    if (const auto& s = f.weapons[i])
      game::trace_hookshot_aim(*s);
    else
      platform::log_printf("HSS aim: %s record unavailable", game::kHookshotWeapons[i].name);
  }
  platform::log_printf("HSS aim: END %s", phase);
}

void HsStoreFeature::clear_aim_display() noexcept {
  aim_marker_.reset();
  aim_capsule_.reset();
  aim_prediction_=game::HssAimContact::Unknown;
  aim_boundary_mask_=0;
}

void HsStoreFeature::stop_aim_history() noexcept {
  history_id_=0;
  history_previous_estimate_.reset();
}

void HsStoreFeature::record_aim_history(AimFrame& f,const game::HssAimQueryTrace& query) noexcept {
  if (!log_aim_history) { stop_aim_history(); return; }
  // A discontinuity starts a new segment. Same-frame render/menu ticks
  // never count as extra observations of the game state.
  if (!history_id_ || f.frame-history_last_frame_>1u) {
    history_id_=++history_next_id_;
    history_previous_estimate_.reset();
    platform::log_printf("HSS history: BEGIN id=%u frame=%u map=%.*s",
        unsigned(history_id_),unsigned(f.frame),int(aim_map_.size()),aim_map_.view().data());
  } else if (history_last_frame_==f.frame) {
    f.history_id=history_id_;
    return;
  }
  f.history_id=history_id_;
  history_last_frame_=f.frame;
  const auto vec=[](std::optional<Vec3> v) {
    std::array<char,64> str{};
    if (v && v->bounded(game::kPlausibleCoord))
      std::snprintf(str.data(),str.size(),"%.5f,%.5f,%.5f",double(v->x),double(v->y),double(v->z));
    else std::snprintf(str.data(),str.size(),"na");
    return str;
  };
  const auto bone=[&](const std::optional<std::array<f32,12>>& m) {
    return vec(m?std::optional<Vec3>(Vec3{(*m)[3],(*m)[7],(*m)[11]}):std::nullopt);
  };
  f64 yaw=0,pitch=0;
  bool angles=false;
  if (f.camera) {
    const auto& c=*f.camera;
    const f32 x=f32(c.at[0]-c.eye[0]),y=f32(c.at[1]-c.eye[1]),z=f32(c.at[2]-c.eye[2]);
    const f32 run=std::hypot(x,z);
    angles=std::isfinite(run) && std::isfinite(y) && (run>1e-8 || std::abs(y)>1e-8);
    if (angles) {
      yaw=std::atan2(x,z)*kRadToDeg;
      if (yaw<0) yaw+=360;
      pitch=std::atan2(y,run)*kRadToDeg;
    }
  }
  const bool step_valid=f.estimate && history_previous_estimate_;
  const f32 step=step_valid?dist(*f.estimate,*history_previous_estimate_):0;
  history_previous_estimate_=f.estimate;
  const auto feet=vec(f.feet),estimate=vec(f.estimate),left=bone(f.weapon_l),right=bone(f.weapon_r);
  platform::log_printf("HSS history: POSE id=%u frame=%u angles=%u pitch=%.5f yaw=%.5f feet=%s estimate=%s stepValid=%u step=%.5f",
      unsigned(f.history_id),unsigned(f.frame),unsigned(angles),pitch,yaw,feet.data(),estimate.data(),unsigned(step_valid),double(step));
  platform::log_printf("HSS history: BONES id=%u frame=%u left=%s right=%s",
      unsigned(f.history_id),unsigned(f.frame),left.data(),right.data());
  const auto shown=vec(aim_marker_);
  platform::log_printf("HSS history: RESULT id=%u frame=%u contact=%s confidence=%s boundary=%u shown=%s reason=%s",
      unsigned(f.history_id),unsigned(f.frame),aim_marker_?accuracy_prediction(aim_prediction_):"unavailable",
      aim_marker_?accuracy_confidence(aim_prediction_,aim_boundary_mask_):"unavailable",
      unsigned(aim_boundary_mask_),shown.data(),query.reason);
  const auto tested=vec(query.has_result?std::optional<Vec3>(query.center):std::nullopt);
  platform::log_printf("HSS history: QUERY id=%u frame=%u has=%u qframe=%u center=%s drift=%.5f lead=%.5f motion=%u interval=%u batch=%s",
      unsigned(f.history_id),unsigned(f.frame),unsigned(query.has_result),unsigned(query.request_frame),tested.data(),
      double(query.drift),double(query.lead),unsigned(query.motion),unsigned(game::hss_aim_interval(query.motion)),query.batch);
  const auto& c=query.samples;
  platform::log_printf("HSS history: CHECKS id=%u frame=%u central=%s tested=%u matching=%u hookable=%u clank=%u no=%u unknown=%u nativeFrame=%u dropped=%u",
      unsigned(f.history_id),unsigned(f.frame),game::hss_aim_contact_name(query.guarded),
      unsigned(c.tested),unsigned(c.matching),unsigned(c.hookable),unsigned(c.clank),unsigned(c.miss),unsigned(c.unknown),unsigned(query.native_frame),unsigned(query.dropped_events));
}

void HsStoreFeature::update_aim_prediction(bool menu_open) noexcept {
  aim_finished_ = {};
  accuracy_release_ = {};
  accuracy_release_history_ = {};
  aim_frozen_=false;
  const auto& env = game::active_env();
  const uptr scene = show_predictor && env ? game::current_scene(env) : 0;
  const uptr link = scene ? game::link_actor() : 0;
  if (!show_predictor || !env || !env.build->hs_vt_hitcheck || !env.build->hs_vt_bullet || !scene || !link) {
    stop_aim_history();
    clear_aim_display();
    aim_previous_.reset();
    aim_last_held_.reset();
    stored_point_check_.reset();
    shot_release_estimate_ = {};
    aim_scene_ = aim_link_ = 0;
    aim_map_={};
    aim_pause_cache_.reset();
    aim_ticks_ = 0;
    aim_inventory_ = false;
    game::hss_predictor_watch(env, 0, 0, 0);
    aim_label_ = show_predictor ? "unavailable" : "";
    return;
  }
  const auto map=game::current_map();
  if (scene != aim_scene_ || link != aim_link_ ||
      (!map.empty() && !aim_map_.empty() && map.view()!=aim_map_.view())) {
    stop_aim_history();
    clear_aim_display();
    aim_pause_cache_.reset();
    aim_label_="aim hookshot";
    game::hss_predictor_watch(env, 0, 0, 0);
    aim_previous_.reset();
    aim_last_held_.reset();
    stored_point_check_.reset();
    shot_release_estimate_ = {};
    aim_scene_ = scene;
    aim_link_ = link;
    aim_map_=map;
    aim_ticks_ = 0;
    aim_inventory_ = false;
  }
  if (!map.empty()) aim_map_=map;
  const auto gd = game::active_gamedata();
  const bool item_pause=gd && (gd->game_paused() || gd->game_pausing());
  if (menu_open || item_pause || game::camera_steer().on()) {
    stop_aim_history();
    if (item_pause && !aim_marker_ && aim_last_held_ && aim_last_held_->estimate &&
        aim_last_held_->native_bound && aim_last_held_->weapons[1] &&
        aim_last_held_->weapons[1]->capsule && game::hookshot_aim_ready(*aim_last_held_->weapons[1]) &&
        hss_fresh_aim_release(game::frame_counter(),aim_last_held_->frame,
                             weapon_record(game::kHookshotKey),aim_last_held_->weapons[1]->rec)) {
      // Item-wheel input can interrupt ZR one frame before pause is visible.
      aim_marker_=aim_last_held_->estimate;
      aim_capsule_=aim_last_held_->weapons[1]->capsule;
      aim_prediction_=aim_last_held_->prediction;
      aim_boundary_mask_=aim_last_held_->boundary_mask;
    }
    if (game::camera_steer().on()) {
      clear_aim_display();
      aim_pause_cache_.reset();
    }
    aim_previous_.reset();
    aim_last_held_.reset();
    stored_point_check_.reset();
    shot_release_estimate_ = {};
    aim_ticks_ = 0;
    game::hss_predictor_request(std::nullopt);
    // A menu pause may be used to enable Force HSS after a normal setup
    // shot. Keep the verified binding only if the same live controller,
    // contact set and world still validate. No private probes while paused.
    const auto l=game::read_hookshot_aim(env,game::kLongshotKey);
    const auto h=game::read_hookshot_aim(env,game::kHookshotKey);
    if (item_pause && !game::camera_steer().on() && h && !h->active &&
        aim_pause_cache_.freeze(game::frame_counter(),h->rec,h->native_bullet,
                               h->native_contact_set,aim_marker_)) {
      const auto& display=*aim_pause_cache_.sample;
      aim_marker_=display.point;
      aim_capsule_=display.capsule;
      aim_prediction_=display.outcome;
      aim_boundary_mask_=display.boundary;
    } else if (!item_pause) {
      aim_pause_cache_.reset();
    }
    aim_frozen_=item_pause && aim_marker_.has_value();
    game::hss_predictor_watch(env,l?l->native_contact_set:0,h?h->native_contact_set:0,
      game::frame_counter(),h?h->native_bullet:0,h?h->native_body:0,h?h->native_actor:0,link);
    // Keep the previous result, colour, confidence and coordinates in the
    // item menu. No calculation resumes before actual gameplay resumes.
    if (!aim_marker_) aim_label_ = item_pause?"aim hookshot":"paused";
    return;
  }

  clear_aim_display();
  AimFrame now{};
  now.frame = game::frame_counter();
  aim_pause_cache_.resume(now.frame);
  now.link_state = game::read_link_state();
  now.feet = env.read_opt<Vec3>(link + game::off::kActorPos);
  if (now.feet && !now.feet->bounded(game::kPlausibleCoord))
    now.feet.reset();
  now.camera = game::CameraSteer::read_pose();
  now.aiming=game::hookshot_aiming(now.link_state,
      platform::effective_game_buttons(platform::npad_input()));
  // These are the states observed in the Fire Temple sample. Bone matrices
  // use the same checked, read-only native getter already used by guard view.
  if (now.aiming && force_!=Force::Load) {
    now.weapon_r = game::actor_bone_matrix(link, "Weapon_R");
    now.weapon_l = game::actor_bone_matrix(link, "Weapon_L");
    if (now.feet && now.camera && now.weapon_l && now.link_state.ground == 1 &&
        (now.link_state.action == 40 || now.link_state.action == 65))
      now.estimate = game::estimate_hookshot_storage_point(*now.feet, *now.camera, *now.weapon_l
          , now.weapon_r ? &*now.weapon_r : nullptr, true
      );
  }
  bool active = false, have_record = false;
  bool edge = false;
  for (usize i = 0; i < now.weapons.size(); ++i) {
    auto& sample = now.weapons[i];
    sample = game::read_hookshot_aim(env, game::kHookshotWeapons[i].key, log_aim);
    if (!sample) {
      shot_release_estimate_[i].reset();
      continue;
    }
    have_record = true;
    active |= sample->active != 0;
    if (!aim_previous_)
      continue;
    const auto& last = aim_previous_->weapons[i];
    if (!last || last->rec != sample->rec) {
      shot_release_estimate_[i].reset();
      continue;
    }
    if (!last->active && sample->active) {
      // Releasing ZR clears the aim HUD immediately, but the game's
      // shot edge may be observed shortly afterward. Use a recent,
      // record-matched aim sample for both manual and forced setups.
      const auto* pre=&*aim_previous_;
      const bool fresh=i==1 && aim_last_held_ && aim_last_held_->weapons[i] &&
          hss_fresh_aim_release(now.frame,aim_last_held_->frame,sample->rec,
                                aim_last_held_->weapons[i]->rec);
      if (fresh) pre=&*aim_last_held_;
      if (log_aim_history && fresh && pre->history_id) {
        accuracy_release_history_[i]=pre->history_id;
        platform::log_printf("HSS history: RELEASE id=%u frame=%u sample=%u",
            unsigned(pre->history_id),unsigned(now.frame),unsigned(pre->frame));
      }
      if (log_accuracy && fresh && force_!=Force::Load && track_[i].have()==0 &&
          have()!=1 && !any_carried_storage())
        accuracy_release_[i]=pre->accuracy_display;
      shot_release_estimate_[i]=(fresh && force_!=Force::Load &&
          track_[i].have()==0 && have()!=1 &&
          pre->weapon==HssAimWeapon::Hookshot) ? pre->estimate : std::nullopt;
      trace_aim_frame(*pre, "PRE-RELEASE", i, true);
      if (log_aim && shot_release_estimate_[i])
        platform::log_printf("HSS aim: comparison mode=%s releasedAfter=%u",
            force_==Force::Hit?"forced":"manual",unsigned(now.frame-pre->frame));
      aim_last_held_.reset();
      trace_aim_frame(now, "FIRST-ACTIVE", i);
      edge = true;
    } else if (last->active && !sample->active) {
      trace_aim_frame(now, "SHOT-END", i);
      aim_finished_[i] = true;
      edge = true;
    }
  }
  game::hss_predictor_watch(env,
    now.weapons[0] ? now.weapons[0]->native_contact_set : 0,
    now.weapons[1] ? now.weapons[1]->native_contact_set : 0, now.frame,
    now.weapons[1] ? now.weapons[1]->native_bullet : 0,
    now.weapons[1] ? now.weapons[1]->native_body : 0,
    now.weapons[1] ? now.weapons[1]->native_actor : 0, link);
  const auto& hook = now.weapons[1];  // Hookshot; Longshot not yet calibrated.
  using P=game::HookshotRecordPresence;
  const bool aiming=now.aiming;
  const bool aim_intent=aiming && now.link_state.ground==1 && !active && force_!=Force::Load;
  const bool eligible_pose=aim_intent && now.estimate.has_value();
  const bool available=game::hss_predictor_available();
  const bool bound=game::hss_predictor_bound();
  now.native_bound=bound;
  const auto hook_presence=hook?P::Present:
      aim_intent?game::hookshot_record_presence(env,game::kHookshotKey):P::Unknown;
  const auto long_presence=now.weapons[0]?P::Present:
      game::hookshot_record_presence(env,game::kLongshotKey);
  const i32 long_stock=game::pouch_stock("Item_Longshot");
  const i32 hook_stock=game::pouch_stock("Item_Hookshot");
  now.weapon=hss_aim_weapon(hook_stock,long_stock,long_presence);
  const bool standard=now.weapon==HssAimWeapon::Hookshot;
  // Use the same refined release estimator for normal/manual shots.
  // Manual timing is not yet calibrated. The collision path is unchanged;
  // there is no approximate fallback for unbound or stale native data.
  const bool normal=eligible_pose && bound && hook && hook->capsule &&
      standard && game::hookshot_aim_ready(*hook) &&
      track_[1].have()==0 && have()!=1 && !any_carried_storage();
  game::HssAimQueryTrace query{};
  if (normal) {
    aim_marker_=now.estimate;
    aim_capsule_=hook->capsule;
    stored_point_check_.reset();
    game::HssOverlapRequest req{*now.estimate,hook->capsule->radius,
                                 hook->capsule->length,now.frame};
    const auto& c=*now.camera;
    const Vec3 aim{f32(c.at[0]-c.eye[0]),f32(c.at[1]-c.eye[1]),f32(c.at[2]-c.eye[2])};
    req.aim_uncertainty=game::hss_ordered_aim_uncertainty(aim.y/aim.length());
    game::hss_predictor_request(req);
    const auto fresh_prediction=game::hss_predictor_result(now.frame,*now.estimate,&aim_boundary_mask_,log_aim_history?&query:nullptr);
    aim_prediction_=fresh_prediction.value_or(game::HssAimContact::Unknown);
    now.prediction=aim_prediction_;
    now.boundary_mask=aim_boundary_mask_;
    if (game::hss_ordered_aim_nominal(now.prediction)!=game::HssAimContact::Unknown) {
      aim_pause_cache_.remember({*now.estimate,*hook->capsule,now.prediction,
          now.boundary_mask,now.frame,hook->rec,hook->native_bullet,hook->native_contact_set});
    } else if (!fresh_prediction && aim_pause_cache_.reuse(now.frame,*now.estimate,hook->rec,
                                     hook->native_bullet,hook->native_contact_set)) {
      // The pause canceled pending real queries. Bridge at most two game
      // frames while the same-position result is re-acquired. Preserve the
      // original point/confidence; diagnostics still record raw unknown.
      const auto& display=*aim_pause_cache_.sample;
      aim_marker_=display.point;
      aim_capsule_=display.capsule;
      aim_prediction_=display.outcome;
      aim_boundary_mask_=display.boundary;
      if (log_aim_history) query.reason="pause_bridge";
    } else if (aim_pause_cache_.pending(now.frame)) {
      // A real movement or identity change invalidates the old sample.
      aim_pause_cache_.reset();
    }
    if (log_accuracy && aim_marker_)
      now.accuracy_display=AccuracyAim{*aim_marker_,aim_prediction_,aim_boundary_mask_,now.frame};
  } else if (log_native && bound && force_==Force::Hit && hook && standard &&
      !active && track_[1].have()==1 && stored_point_check_ && now.frame-stored_point_check_->frame<=20u) {
    const auto& a=*stored_point_check_;
    game::hss_predictor_request(game::HssOverlapRequest{
        a.center,a.geometry.radius,a.geometry.length,a.frame,true});
  } else {
    stored_point_check_.reset();
    game::hss_predictor_request(std::nullopt);
  }
  if (log_aim_history && aiming && !active && standard && force_!=Force::Load &&
      track_[1].have()!=1 && have()!=1 && !any_carried_storage()) {
    if (!normal) query.reason=!available?"native_unavailable":!bound?"unbound":
        !eligible_pose?"pose_unavailable":!hook || !hook->capsule?"weapon_unavailable":
        !game::hookshot_aim_ready(*hook)?"not_ready":"storage_unknown";
    record_aim_history(now,query);
  } else stop_aim_history();
  if (active || have()==1 || any_carried_storage() || force_==Force::Load ||
      !standard || (hook && aim_pause_cache_.sample &&
        !aim_pause_cache_.identity(hook->rec,hook->native_bullet,hook->native_contact_set)))
    aim_pause_cache_.reset();
  if (eligible_pose && standard && hook && game::hookshot_aim_ready(*hook) &&
      track_[1].have()==0 && have()!=1)
    aim_last_held_=now;
  else if (aiming || active || force_==Force::Load ||
           !hook || (aim_last_held_ && (!aim_last_held_->weapons[1] ||
             !hss_fresh_aim_release(now.frame,aim_last_held_->frame,hook->rec,
                                    aim_last_held_->weapons[1]->rec))))
    aim_last_held_.reset();
  // Trace after assigning now.prediction so IDLE logs reflect the HUD.
  // Once every 30 aiming frames, plus exact shot edges. Keep both
  // weapon snapshots for tracking and ownership diagnostics.
  if (log_aim && aim_intent && (!aim_previous_ || !aim_previous_->aiming || bound!=aim_previous_->native_bound || aim_ticks_%60u==0)) {
    platform::log_printf("HSS aim startup: frame=%u hook=%u longshot=%u hookStock=%d longStock=%d aimWeapon=%u nativeAvailable=%u nativeBound=%u feet=%u camera=%u boneL=%u estimate=%u",
      unsigned(now.frame),unsigned(hook_presence),unsigned(long_presence),
      int(hook_stock),int(long_stock),unsigned(now.weapon),unsigned(available),unsigned(bound),
      unsigned(now.feet.has_value()),unsigned(now.camera.has_value()),unsigned(now.weapon_l.has_value()),
      unsigned(now.estimate.has_value()));
  }
  const bool idle_trace = aim_intent && (aim_ticks_++ % 30u == 0);
  if (log_aim && idle_trace) {
    trace_aim_frame(now, "IDLE");
    game::trace_link_aim_queries(env, !aim_inventory_);
    aim_inventory_ = true;
  } else if (log_aim && edge) {
    game::trace_link_aim_queries(env, !aim_inventory_);
    aim_inventory_ = true;
  }
  if (have_record || aiming)
    aim_previous_ = now;
  else
    aim_previous_.reset();
  // Show the missing prerequisite. Eligible predictions override this label below.
  if (active) aim_label_="shot";
  else if (force_==Force::Load) aim_label_="load HSS selected";
  else if (!aiming) aim_label_="aim hookshot";
  else if (now.weapon==HssAimWeapon::Longshot) aim_label_="longshot unsupported";
  else if (const auto wait=hss_native_wait_label(available,bound); !wait.empty()) aim_label_=wait;
  else if (!standard) aim_label_="weapon inventory unavailable";
  else if (now.link_state.ground!=1) aim_label_="not grounded";
  else if (!now.estimate) aim_label_="pose unavailable";
  else if (!hook || !hook->capsule || hook_presence==P::Unknown)
    aim_label_="weapon data unavailable";
  else if (!game::hookshot_aim_ready(*hook)) aim_label_="waiting for hookshot";
  else aim_label_="storage state unknown";
}

void HsStoreFeature::log_completed_aim_shot() noexcept {
  for (usize i = 0; i < aim_finished_.size(); ++i) {
    if (!aim_finished_[i])
      continue;
    const auto estimate = shot_release_estimate_[i];
    shot_release_estimate_[i].reset();
    const auto& storage = track_[i].storage;
    const char* name = game::kHookshotWeapons[i].name;
    if (storage.state == game::HookshotStorage::Held && storage.pos) {
      const Vec3 p = *storage.pos;
      if (log_aim)
        platform::log_printf("HSS aim: STORED %s %.4f %.4f %.4f contact=%d hookable=%d",
                           name, double(p.x), double(p.y), double(p.z),
                           storage.contact ? int(*storage.contact) : -1,
                           storage.hookable ? int(*storage.hookable) : -1);
      if (estimate && !track_[i].shot_used) {
        const Vec3 delta = p - *estimate;
        if (log_aim)
          platform::log_printf(track_[i].shot_forced?
            "HSS aim: ESTIMATE ERROR %s delta %.5f %.5f %.5f distance=%.5f":
            "HSS aim: MANUAL ESTIMATE ERROR %s delta %.5f %.5f %.5f distance=%.5f",
                             name, double(delta.x), double(delta.y), double(delta.z), double(delta.length()));
        if (log_native && track_[i].shot_forced && game::hss_predictor_bound() && i == 1 && force_ == Force::Hit && aim_previous_ &&
            aim_previous_->weapon==HssAimWeapon::Hookshot && aim_previous_->weapons[i] && aim_previous_->weapons[i]->capsule) {
          const auto geom = *aim_previous_->weapons[i]->capsule;
          // Get an explicit live selector snapshot on the actual request
          // frame, including empty sets and repeated shots at one position.
          // Read-only: leave normal w.storage and all HUD state unchanged.
          if (const uptr rec=weapon_record(game::kHookshotWeapons[i].key);
              rec && rec==track_[i].rec) {
            (void)game::read_hookshot_storage(game::active_env(),rec,true,true);
          }
          stored_point_check_ = StoredPointCheck{p, geom, aim_previous_->frame};
          game::hss_predictor_request(game::HssOverlapRequest{
            p,geom.radius,geom.length,aim_previous_->frame,true});
        }
      }
    } else if (log_aim) {
      platform::log_printf("HSS aim: SHOT-END %s no confirmed storage state=%u", name,
                           unsigned(storage.state));
    }
  }
}

void HsStoreFeature::on_frame(bool menu_open) noexcept {
  editor_frame(menu_open);
  game::hss_predictor_set_diagnostic_logging(log_native);
  game::hss_predictor_set_rejected_body_logging(log_rejected_bodies);
  // Sample the native state before any Force HSS hit or synthetic load write.
  update_aim_prediction(menu_open);

  if (log_accuracy) {
    // Snapshot exactly the status readout before shot tracking changes it.
    render::HssFrame hud{};
    fill_status_hud(hud);
    accuracy_display_held_=!hud.visible?"unavailable":hud.carried?"carried":
        hud.uncertain?"unknown":hud.stored?"yes":"no";
    accuracy_display_contact_=!hud.visible || !hud.stored || !hud.contact?"unknown":
        !*hud.contact?"no":!hud.hookable?"unknown":*hud.hookable?"hookable":"clank";
  }
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i)
    weapon_frame(i);
  update_retained_storage();
  if (log_accuracy)
    for (usize i=0;i<track_.size();++i)
      if (accuracy_[i].id && !track_[i].shot_on) accuracy_finish(i);
  trace_storage_transition();
  log_completed_aim_shot();
  // An unowned Longshot may have a cold or unreadable record; only the
  // standard Hookshot must be confirmed empty. Still refuse known held
  // storage from either weapon.
  if (have()==1 || any_carried_storage()) aim_pause_cache_.reset();
  if (!aim_frozen_ && aim_marker_ && (track_[1].have()!=0 || have()==1 || any_carried_storage())) clear_aim_display();
  if (aim_marker_) {
    // Only the native ordered prediction drives this HUD; confidence
    // changes never replace its central outcome text.
    aim_label_=game::hss_ordered_aim_label(aim_prediction_);
  } else if (have()==1 || any_carried_storage()) {
    aim_label_="";
  }
  hook_track_frame();
}

void HsStoreFeature::on_input(platform::InputArbitrator& arb) noexcept {
  // Release only our synthetic press. Real, buffered and remote B inputs stay intact.
  if (pressing_b_) {
    arb.test_buttons &= ~platform::btn::B;
    pressing_b_ = false;
  }
  if (arb.block_game || arb.hold_game || arb.freecam_game)
    return;
  editor_hotkeys(arb);
  if (force_ != Force::Load)
    return;

  for (auto& w : track_) {
    if (!w.load || !w.load->extending || w.load->cancel_sent)
      continue;
    const auto gd = game::active_gamedata();
    if (!gd || gd->game_paused() || gd->game_pausing())
      return;

    // Only a setup shot has a pending position. Tap B once in outward flight,
    // then leave retraction to the game and apply storage on the usual idle edge.
    arb.test_buttons |= platform::btn::B;
    pressing_b_ = true;
    w.load->cancel_sent = true;
    platform::log_printf("load HSS: B cancel on shot frame %d", w.shot_frames);
  }
}

void HsStoreFeature::on_ui_frame(render::UiFrame& ui) noexcept {
  auto& hud = ui.hss;
  hud = {};
  if (show_predictor && game::link_actor()) {
    hud.aim = aim_label_;
    if (aim_marker_) {
      const auto confidence=show_aim_confidence?
          game::hss_ordered_aim_confidence_label(aim_prediction_,aim_boundary_mask_):std::string_view{};
      const auto& p=*aim_marker_;
      hud.set_aim_details(show_aim_coordinates,p.x,p.y,p.z,confidence);
      const auto color_class=game::hss_ordered_aim_nominal(aim_prediction_);
      switch (color_class) {
        case game::HssAimContact::SampledHookable:
        case game::HssAimContact::Hookable: hud.aim_rgb = render::HssFrame::kGreen; break;
        case game::HssAimContact::SampledClank:
        case game::HssAimContact::Clank: hud.aim_rgb = 0xFF5959u; break;
        case game::HssAimContact::SampledMiss:
        case game::HssAimContact::Miss: hud.aim_rgb = 0xA6A6A6u; break;
        case game::HssAimContact::Mixed:
        case game::HssAimContact::NearHookable:
        case game::HssAimContact::NearClank:
        case game::HssAimContact::Near: hud.aim_rgb = 0xFFC04Du; break;
        default: break;
      }
    }
  }
  fill_status_hud(hud);
}

void HsStoreFeature::fill_status_hud(render::HssFrame& hud) noexcept {
  if (!show_status || !game::link_actor())
    return;
  hud.visible = true;
  for (const Track& w : track_) {
    if (w.storage.state == game::HookshotStorage::Unknown)
      hud.uncertain = true;
    if (w.have() <= 0)
      continue;
    hud.uncertain = false;
    hud.stored = true;
    // Position and contact must describe the same weapon on the same frame.
    hud.contact = w.storage.contact;
    hud.hookable = w.storage.hookable;
    hud.contact_pending = w.contact_refresh != ContactRefresh::Live;
    const auto& p = w.storage.pos;
    if (!p || !show_status_coordinates)
      break;
    std::snprintf(hud.coords.data(), hud.coords.size(), "X: %.2f   Y: %.2f   Z: %.2f",
                  static_cast<double>(p->x), static_cast<double>(p->y), static_cast<double>(p->z));
    break;
  }
  if (!hud.stored) {
    for (usize i=0;i<retained_.size();++i) {
      if (!carried_storage(i)) continue;
      hud.stored=true;
      hud.uncertain=true;
      hud.carried=true;
      hud.contact.reset();
      hud.hookable.reset();
      if (show_status_coordinates) {
        const auto& p=retained_[i]->pos;
        std::snprintf(hud.coords.data(),hud.coords.size(),"X: %.2f   Y: %.2f   Z: %.2f",
                     double(p.x),double(p.y),double(p.z));
      }
      break;
    }
  }
}

std::optional<Vec3> HsStoreFeature::hook_pos() const noexcept {
  if (const auto p = hook_out_pos())
    return p;
  if (!have_hook_far_)
    return std::nullopt;
  return hook_far_;
}

void HsStoreFeature::draw_capsules(render::Overlay3D& ov, Vec3 link) const noexcept {
  ov.set_source(render::OverlaySource::HookshotCapsule);
  // Wireframe rings, tube and hemispherical end caps; cyan = live,
  // green = held storage, amber = predicted stationary capsule.
  auto capsule = [&](const game::HookshotBodyCapsule& c,u32 color) noexcept {
    // Held geometry is a world-space marker, not limited to 40m from Link.
    if (c.stored) {
      if (!c.a.bounded(game::kMaxWorldCoord) || !c.b.bounded(game::kMaxWorldCoord)) return;
    } else if (!near_link(c.a,link) || !near_link(c.b,link)) return;
    const Vec3 axis=(c.b-c.a).normalized();
    if (axis.len_sq()<0.5f) return;
    const Vec3 p=axis.cross(axis.y>0.9f || axis.y<-0.9f ? Vec3{1,0,0}:Vec3{0,1,0}).normalized();
    const Vec3 q=axis.cross(p);
    // Fixed 30-degree rings and 15-degree meridians. Avoid compiler
    // fusion into an unimported sincosf in the injected module.
    constexpr int n=12, half=6;
    constexpr std::array<f32,n> ring_cos{1,.8660254f,.5f,0,-.5f,-.8660254f,
                                        -1,-.8660254f,-.5f,0,.5f,.8660254f};
    constexpr std::array<f32,n> ring_sin{0,.5f,.8660254f,1,.8660254f,.5f,
                                         0,-.5f,-.8660254f,-1,-.8660254f,-.5f};
    constexpr std::array<f32,half+1> cap_cos{1,.9659258f,.8660254f,.7071068f,.5f,.2588190f,0};
    constexpr std::array<f32,half+1> cap_sin{0,.2588190f,.5f,.7071068f,.8660254f,.9659258f,1};
    auto radial=[&](int i) noexcept {
      return p*ring_cos[i%n]+q*ring_sin[i%n];
    };
    for (int i=0;i<n;++i) {
      const Vec3 r=radial(i)*c.radius, next=radial(i+1)*c.radius;
      ov.line(c.a+r,c.a+next,color,false);
      ov.line(c.b+r,c.b+next,color,false);
      if (i%3==0) {
        ov.line(c.a+r,c.b+r,color,false);
        for (int end=0;end<2;++end) {
          const Vec3 center=end?c.b:c.a, d=end?axis:-axis;
          Vec3 prev=center+r;
          for (int j=1;j<=half;++j) {
            const Vec3 v=center+r*cap_cos[j]+d*(c.radius*cap_sin[j]);
            ov.line(prev,v,color,false);
            prev=v;
          }
        }
      }
    }
  };
  for (usize i=0;i<game::kHookshotWeapons.size();++i) {
    if (const auto c=game::read_hookshot_body(game::active_env(),game::kHookshotWeapons[i].key,storage_continuity(i)))
      capsule(*c,c->stored?0xFF50E080u:0xFF50D8FFu);
    else if (carried_storage(i) && retained_[i]->capsule)
      capsule(*retained_[i]->capsule,0xFFFFB84Du);
  }
  // Optional forecast only when the predictor has a fresh aim point
  // and a verified native shape; independent live viewer otherwise.
  if (show_predictor && aim_marker_ && aim_capsule_)
    if (const auto c=game::hookshot_stationary_capsule(*aim_marker_,*aim_capsule_))
      capsule(*c,0xFFFFB84Du);
  ov.set_source(render::OverlaySource::Other);
}

void HsStoreFeature::refresh_paused_capsule(render::Overlay3DList& list) noexcept {
  if (!capsule_overlay_dirty_ || !list.has_camera)
    return;
  const auto link = game::link_drawn_pos();
  if (!link)
    return;

  list.lines.erase_if([](const render::OverlayLine& line) noexcept { return line.hookshot_capsule(); });
  render::Overlay3D ov(list);
  draw_capsules(ov, *link);
  capsule_overlay_dirty_ = false;
}

void HsStoreFeature::on_overlay(render::Overlay3D& ov) noexcept {
  const auto link = game::link_drawn_pos();
  if (!link || (!show_overlay && !show_hookshot_hitbox && (!show_predictor || !aim_marker_)))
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

  // Amber cross is the estimated near-Link storage centre only, never a
  // contact result. No extra overlay when the predictor is off.
  if (show_predictor && aim_marker_ && near_link(*aim_marker_, *link))
    cross(*aim_marker_, 0.10f, 0xFFFFB84Du);
  if (show_hookshot_hitbox) {
    draw_capsules(ov, *link);
    capsule_overlay_dirty_ = false;
  }
  if (!show_overlay)
    return;

  // each weapon's start and aimed spot, while a shot runs or storage holds it
  Vec3 start{};
  bool have_start = false;
  for (usize i = 0; i < game::kHookshotWeapons.size(); ++i) {
    const uptr rec = weapon_record(game::kHookshotWeapons[i].key);
    if (!rec || !(u8_at(rec + kRecActive) || track_[i].have() > 0))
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
      sub.setting_toggle("show HSS status", show_status)
          .hint("show HSS and contact type together. Contact alone does not guarantee a pull.");
      sub.setting_toggle("show stored coordinates", show_status_coordinates)
          .indent(2).hint("show the actual stored HSS position under its status.");
      if (set_storage_available()) {
        sub.submenu("HSS editor", [this](app::MenuBuilder& editor) noexcept { build_editor(editor); })
            .hint("set and edit live hookshot storage and keep named points between sessions");
        sub.setting_toggle("HSS predictor", show_predictor)
            .hint("predict HSS using the native collision engine. Fire hookshot once to initialize. Works with or without force hookshot storage.");
        sub.setting_toggle("show predicted coordinates", show_aim_coordinates)
            .indent(2).hint("show the estimated storage position while aiming, not Link's position.");
        sub.setting_toggle("show confidence", show_aim_confidence)
            .indent(2).hint("show the prediction's internal confidence; checks are not a probability.");
      }
      sub.submenu("HSS diagnostic logging", [&](app::MenuBuilder& diag) {
        diag.check("accuracy trials", [this]() noexcept { return log_accuracy; },
                  [this](bool on) noexcept { set_accuracy_logging(on); })
            .hint("record each shot, its displayed prediction and actual shot state. Mark the last shot for independent ground truth.");
        diag.toggle("aim history logs", log_aim_history)
            .hint("record camera angles, Link and weapon bone positions, displayed contact and confidence, query freshness and nearby checks each aiming frame.");
        diag.toggle("aim and pose logs", log_aim)
            .hint("release pose, weapon data and estimated versus stored position.");
        diag.toggle("held contact logs", log_contact)
            .hint("extra contact and shape details while storage is held.");
        diag.toggle("storage transition logs", log_transitions)
            .hint("trace the storage controller across storage changes and area loads.");
        diag.toggle("native collision logs", log_native)
            .hint("verbose physics queries, materials and exact stored-point comparisons.");
        diag.toggle("rejected body logs", log_rejected_bodies)
            .hint("record motion, identity and bounds of bodies rejected by the native predictor, without verbose collision logs.");
        diag.submenu("mark last accuracy shot", [&](app::MenuBuilder& mark) {
          mark.action("observed hookable", [this]() noexcept { accuracy_mark("hookable"); });
          mark.action("observed clank", [this]() noexcept { accuracy_mark("clank"); });
          mark.action("observed no contact", [this]() noexcept { accuracy_mark("no"); });
          mark.action("observed no HSS", [this]() noexcept { accuracy_mark("not_hss"); });
          mark.action("discard last trial", [this]() noexcept { accuracy_mark("discard"); });
        }).hint("label actual storage activation, not the HUD prediction. Use no HSS only for a shot known not to use storage.");
      }).hint("choose diagnostic logs independently; all start off each restart.");
      sub.setting_toggle("show hookshot hitbox", show_hookshot_hitbox)
          .hint("cyan: live capsule; green: held storage; amber: predicted capsule. Only verified native shapes.");
      sub.setting_toggle("show hookshot hook", show_overlay)
          .hint("gold box: the hook out; grey cross: where a hook was put away; red: the shot's aim");
    });
    // 1.0.0 only: hidden where the trick doesn't work.
    if (force_available() || set_storage_available()) {
      link.submenu("actions", [&](app::MenuBuilder& sub) {
        if (force_available())
          sub.check("force hookshot storage", [this]() noexcept { return force_ == Force::Hit; },
                    [this](bool on) noexcept { set_force(on ? Force::Hit : Force::Off); })
              .hint("a bomb's medium hit the moment a hookshot shot starts");
        if (set_storage_available())
          sub.check("force load hookshot storage", [this]() noexcept { return force_ == Force::Load; },
                    [this](bool on) noexcept { set_force(on ? Force::Load : Force::Off); })
              .hint("tap B automatically as the hook extends. Fire again to use Link's stored position. No damage or save load.");
      });
    }
  });
}

void HsStoreFeature::on_settings(app::SettingsVisitor& v) noexcept {
  v.visit("hookshot_hook_shown", show_overlay);
  // Preserve saved settings keys from earlier HSS builds.
  v.visit("hookshot_body_hitbox_shown", show_hookshot_hitbox);
  v.visit("hookshot_status_shown", show_status);
  v.visit("hookshot_status_coordinates", show_status_coordinates);
  v.visit("hookshot_aim_diagnostic", show_predictor);
  v.visit("hookshot_aim_coordinates", show_aim_coordinates);
  v.visit("hookshot_aim_confidence", show_aim_confidence);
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
