// Model two live weapon records, the hook actors and the native functions used by the
// storage writer. Drive the actual menu, per-frame tracker and game/hookshot.cpp together.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <limits>

#include "app/ui/builder.hpp"
#include "features/link/hsstore.hpp"
#include "fakes/fake_log.hpp"
#include "game/builds.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/hss_release_pose.hpp"
#include "game/hss_native_material.hpp"
#include "game/offsets.hpp"
#include "platform/input.hpp"
#include "render/ui_frame.hpp"
#include "render/overlay3d.hpp"

using namespace gz;
using namespace gz::game;
using namespace gz::game::hsoff;

namespace {

struct Memory final : platform::IMemory {
  uptr base{};
  std::array<u8, 0xC000> bytes{};
  unsigned writes{};
  uptr fail_read = 0;
  void begin_frame() noexcept override {}
  bool is_mapped(uptr addr, usize n, platform::MemPerms) noexcept override {
    return addr >= base && n <= bytes.size() && addr - base <= bytes.size() - n;
  }
  Result<void, platform::MemError> read_bytes(uptr addr, std::span<u8> out) noexcept override {
    // Native shape getter slots lie in the main module, outside this small
    // mock object's memory window. Model the verified read-only slot.
    if (addr!=fail_read && addr==base+0x4bcbd60u+0x60u && out.size()==sizeof(uptr)) {
      const uptr fn=base+0x48d1d0u;
      std::memcpy(out.data(),&fn,sizeof(fn));
      return {};
    }
    if (addr!=fail_read && out.size()==sizeof(uptr)) {
      for (auto [off,fn]:std::array<std::pair<u32,u32>,2>{{
          {kHssWaterShapeVt+0x10,0x3807a50},{kHssWaterShapeVt+0x18,0x216e50}}}) {
        if (addr==base+off) {
          const uptr value=base+fn; std::memcpy(out.data(),&value,sizeof(value)); return {};
        }
      }
    }
    if (addr!=fail_read && out.size()==sizeof(u32)) {
      for (auto [off,word]:std::array<std::pair<u32,u32>,4>{{
          {0x3807a50,0x52800160},{0x3807a54,0xd65f03c0},
          {0x216e50,0xf9400400},{0x216e54,0xd65f03c0}}}) {
        if (addr==base+off) {
          std::memcpy(out.data(),&word,sizeof(word)); return {};
        }
      }
    }
    if (addr == fail_read || !is_mapped(addr, out.size(), platform::MemPerm::Read))
      return Err(platform::MemError::Unmapped);
    std::memcpy(out.data(), bytes.data() + (addr - base), out.size());
    return {};
  }
  Result<void, platform::MemError> write_bytes(uptr addr, std::span<const u8> in) noexcept override {
    if (!is_mapped(addr, in.size(), platform::MemPerm::Write))
      return Err(platform::MemError::Unmapped);
    ++writes;
    std::memcpy(bytes.data() + (addr - base), in.data(), in.size());
    return {};
  }
} mem;

template <typename T>
void put(uptr addr, T v) { assert(mem.write<T>(addr, v)); }
template <typename T>
T get(uptr addr) { return mem.read<T>(addr).value(); }

BuildOffsets build = kBuilds[0];
platform::InputArbitrator arb;
using platform::btn::A;
using platform::btn::B;
unsigned moves;
constexpr u32 kEmpty = 0xFFFFFFFFu;
constexpr Vec3 kFeet{-4.5f, 8.25f, 17.875f}, kAim{12, 44, 6}, kAfter{1, 5, -9};
uptr link, scene_slot, buckets;

bool bind_link(uptr ref, uptr actor, u32 flags) {
  put<uptr>(ref + 8, actor ? get<uptr>(actor + off::kActorHandleEntry) : 0);
  put(ref + 0x10, actor ? get<u32>(actor + 0x18) : kEmpty);
  put<u16>(ref + 0x16, flags);
  return true;
}
bool move_hook(uptr phys, const f32* pos, const f32* rot, bool immediate) {
  assert(immediate);
  ++moves;
  const uptr actor = get<uptr>(phys);
  put(actor + off::kActorPos, Vec3{pos[0], pos[1], pos[2]});
  return true;
}
void suppress(uptr body, bool on) { put<u64>(body + 0x70, on ? 1ull << 11 : 0); }
void enable(uptr bullet) { put<u32>(bullet + 0x48, 1); }
void disable(uptr bullet) { put<u32>(bullet + 0x48, 0); }
template <u32 Offset, usize Count>
void set_motion(uptr bullet, const f32* values) {
  std::array<f32, Count> data;
  std::memcpy(data.data(), values, sizeof(data));
  put(bullet + Offset, data);
}

void actor_slot(uptr actor, uptr slot, u32 id) {
  put(actor + 0x18, id);
  put(actor + off::kActorHandleEntry, slot);
  put(slot + 0x40, actor);
  put(slot + 0x48, id);
}

// Each record has its own hook, shootable component, inline cache, query and physics controller.
struct Weapon {
  uptr rec, hook, comp, cached, query, bullet, body;
  u32 key;
};

Weapon weapon(usize i) {
  const uptr base = mem.base + 0x6000 + i * 0x3000;
  return {base, base + 0x100, base + 0xA00, base + 0xB68, base + 0x1C00,
          base + 0x2200, base + 0x2400, kHookshotWeapons[i].key};
}

void setup_weapon(usize i) {
  const auto [rec, hook, comp, cached, query, bullet, body, key] = weapon(i);
  const uptr bucket = buckets + 0x38 * i, comps = rec + 0x500, slot = rec + 0x900;
  put(bucket, key);
  put<u32>(bucket + 8, 1);
  put(bucket + 0x10, rec);
  actor_slot(hook, slot, 100 + i);
  put(hook + off::kActorName, rec + 0x960);
  std::memcpy(mem.bytes.data() + (rec - mem.base) + 0x960, "Shootable_Hook", 15);
  put(hook + off::kActorComponents, comps);
  for (const uptr r : {rec, cached}) {
    bind_link(r + 0x20, hook, 0);
    bind_link(r + 0x38, mem.base + 0x5100, 0);  // discard this external target on load storage
    put(r + 0x50, rec + 0x990);
    put(r + kRecStart, Vec3{5, 9, 10});
    put(r + kRecTarget, kAim);
    put<u8>(r + kRecReady, 1);
  }
  put(comps + 0x3D0, comp);
  put(comp, mem.base + 0x12340);
  put(comp + 0x18, hook);
  put<u32>(comp + 0xD8, 7);
  for (usize j = 0; j < kHookshotStates; ++j) {
    const uptr state = rec + 0x1000 + 0x180 * j;
    put(comp + 0x38 + 8 * j, state);
    put(state, mem.base + 0x12400 + 8 * j);
    put(state + 0x18, hook);
    put(state + 0x48, comp);
    if (j == 0)
      put(comp + 0x30, state);
    if (j == 2)
      bind_link(state + 0xF8, link, 0);
  }
  const uptr queries = rec + 0x1A00;
  put(comps + 0x338, queries);
  put(queries + 0x20, queries + 0x40);
  put<u32>(queries + 0x2C, 1);
  put(queries + 0x40, 0x72CE0D7Bu);
  put(queries + 0x48, query);
  put(query, mem.base + *build.hs_vt_hitcheck);
  put<u16>(query + 0x94, 1);
  const uptr phys = rec + 0x1D00, root = rec + 0x1E00, table = rec + 0x2000;
  put(comps + 0x50, phys);
  put(phys, hook);
  put(phys + 0x20, root);
  put(root + 0xE0, table);
  put(root + 0x190, body);
  put<u32>(table + 8, 1);
  put(table + 0x10, table + 0x30);
  put(table + 0x30, bullet);
  put(table + 0x38, 0x59F6B911u);
  put(bullet, mem.base + *build.hs_vt_bullet);
  put(bullet + 0xF0, rec + 0x2600);
  put<u32>(bullet + 0xF8, 2);
  put(body, mem.base + 0x12A00);
}

void setup() {
  mem.bytes.fill(0);
  mem.fail_read = 0;
  arb = {};
  moves = 0;
  const auto addr = [](auto fn) { return reinterpret_cast<uptr>(fn); };
  mem.base = (std::min({addr(bind_link), addr(move_hook), addr(suppress), addr(enable), addr(disable),
                        addr(set_motion<0x4C, 3>), addr(set_motion<0x58, 9>),
                        addr(set_motion<0x7C, 3>), addr(set_motion<0x88, 3>)}) - 0x1000) & ~uptr{7};
  const auto offset = [addr](auto fn) { return static_cast<u32>(addr(fn) - mem.base); };
  build = kBuilds[0];
  build.hs_actor_link_bind = offset(bind_link);
  build.actor_force_set_pos.value = offset(move_hook);
  build.cct_force_no_hit.value = offset(suppress);
  build.hs_bullet_enable = offset(enable);
  build.hs_bullet_disable = offset(disable);
  build.hs_bullet_set_pos = offset(set_motion<0x4C, 3>);
  build.hs_bullet_set_rot = offset(set_motion<0x58, 9>);
  build.hs_bullet_set_vel = offset(set_motion<0x7C, 3>);
  build.hs_bullet_set_ang_vel = offset(set_motion<0x88, 3>);
  build.link_paths[0] = {0x100, 0x80};
  build.scene_mgr_ptr.value = 0x108;
  const uptr holder = mem.base + 0x1000, comps = mem.base + 0x2600, ai = mem.base + 0x2B00;
  scene_slot = holder + 0x1F0;
  link = mem.base + 0x2000;
  buckets = mem.base + 0x2C00;
  put(mem.base + 0x100, holder);
  put(mem.base + 0x108, holder);
  put(holder + 0x80, link);
  put(scene_slot, mem.base + 0x1400);
  put(link, mem.base + build.vt_linkobj);
  actor_slot(link, mem.base + 0x2500, 1);
  put(link + off::kActorPos, kFeet);
  put(link + off::kActorComponents, comps);
  put(comps + off::kCompBase, mem.base + 0x3000);
  put(comps + 0x3D8, ai);
  put(ai + 0x20, buckets);
  put<u32>(ai + 0x2C, 2);
  actor_slot(mem.base + 0x5100, mem.base + 0x5500, 12);
  put(mem.base + 0x5100 + off::kActorName, mem.base + 0x5580);
  std::memcpy(mem.bytes.data() + 0x5580, "Target", 7);
  for (usize i = 0; i < 2; ++i)
    setup_weapon(i);
  set_active_env({&mem, mem.base, &build});
}

using features::HsStoreFeature;

const app::ToggleData* action(HsStoreFeature& f, std::string_view label,
                              std::string_view submenu = "actions") {
  auto& ms = app::menu_system();
  ms.reset();
  app::MenuBuilder root(ms, ms.root_page());
  f.on_menu(root);
  const auto page = submenu=="HSS diagnostic logging"?
      root.submenu("link").submenu("scene interaction").submenu(submenu).page_id():
      root.submenu("link").submenu(submenu).page_id();
  for (const auto& item : ms.page(page)->items)
    if (item.label == label)
      return std::get_if<app::ToggleData>(&item.data);
  return nullptr;
}

constexpr auto kLoad = "force load hookshot storage";
constexpr auto kHit = "force hookshot storage";

void tick(HsStoreFeature& f, const Weapon& w, bool active, u8 state, bool ready = false) {
  put<u8>(w.rec + kRecActive, active);
  put<u8>(w.rec + kRecState, state);
  put<u8>(w.rec + kRecReady, ready);
  mem.writes = 0;
  f.on_frame(arb.block_game);
  f.on_input(arb);
}

// Independently model a stored weapon without ever calling the mod's writer.
void arm_live(const Weapon& w, Vec3 pos) {
  put<u8>(w.rec + kRecReady, 0);
  put<u8>(w.rec + 0xD9, 0x6A);
  enable(w.bullet);
  suppress(w.body, true);
  put(w.bullet + 0x4C, pos);
}

u64 game_buttons(u32 physical = 0) {
  nn::hid::NpadFullKeyState pad{};
  pad.buttons = physical;
  platform::filter_npad_states(arb, &pad, 1);
  return pad.buttons;
}

// Reuse one frame to catch stale positions after a shot, restore, or menu toggle.
void expect_hud(HsStoreFeature& f, bool stored, std::string_view coords = {}, bool visible = true,
                std::optional<bool> contact = std::nullopt, bool uncertain = false,
                std::optional<bool> hookable = std::nullopt) {
  static render::UiFrame ui;
  const unsigned before = mem.writes;
  f.on_ui_frame(ui);
  assert(mem.writes == before);
  assert(ui.hss.visible == visible && ui.has_panels() == visible);
  assert(ui.hss.stored == stored && ui.hss.coords.data() == coords);
  assert(ui.hss.uncertain == uncertain && ui.hss.contact == contact);
  assert(ui.hss.label() == (uncertain ? "Have HSS: ?" : stored ? "Have HSS: yes" : "Have HSS: no"));
  assert(ui.hss.rgb() == (uncertain ? 0xFFD06Bu : stored ? 0x64F591u : 0xFF5959u));
  const auto label = !stored ? "" : !contact ? "Contact: ?" : !*contact ? "Contact: no" :
      !hookable ? "Contact: unknown" :
      *hookable ? "Contact: hookable" : "Contact: clank";
  const u32 color = !contact.value_or(false) || !hookable ? 0xFFD06Bu :
      *hookable ? 0x64F591u : 0xFF5959u;
  assert(ui.hss.contact_label() == label);
  assert(ui.hss.contact_rgb() == color);
}

void test_editor_hotkey_chords() {
  using app::Command;
  namespace btn = platform::btn;
  struct Chord { Command command; u32 modifiers, dpad; Command shorter; };
  constexpr u32 push = btn::R | btn::X;
  constexpr u32 edit = push | btn::A;
  constexpr std::array cases = {
      Chord{Command::HssPushForward, push, btn::DUp, Command::SavePos},
      Chord{Command::HssPushBackward, push, btn::DDown, Command::LoadPos},
      Chord{Command::HssPushLeft, push, btn::DLeft, Command::MenuReturn},
      Chord{Command::HssPushRight, push, btn::DRight, Command::Watches},
      Chord{Command::HssDecreaseStep, edit, btn::DLeft, Command::Timer},
      Chord{Command::HssIncreaseStep, edit, btn::DRight, Command::ResetJs},
      Chord{Command::HssCreatePointHere, edit, btn::DUp, Command::SavePos},
      Chord{Command::HssSetPointAtLink, edit, btn::DDown, Command::LoadPos},
  };
  for (const auto& [cmd, modifiers, dpad, shorter] : cases) {
    app::BindManager binds;
    const u32 chord = modifiers | dpad;
    assert(binds.mask(cmd) == chord && binds.mask(Command::Ragdoll) == btn::R3);
    binds.update(btn::R);
    binds.update(modifiers);
    assert(!binds.triggered(cmd));
    binds.update(chord);
    assert(binds.triggered(cmd) && !binds.triggered(shorter));
    for (const auto other : app::kHssEditorCommands)
      assert(other == cmd || !binds.triggered(other));
    binds.update(chord);
    assert(!binds.triggered(cmd));
    binds.update(modifiers);
    binds.update(chord);
    assert(binds.triggered(cmd));
  }
}

void test_editor_hotkeys_keep_item_wheel() {
  setup();
  HsStoreFeature f;
  auto& binds = app::binds();
  namespace btn = platform::btn;
  auto expect_buttons = [&](u32 held, u32 expected) {
    binds.update(held);
    arb.hide_from_game = 0;
    f.on_input(arb);
    assert(game_buttons(held) == expected);
  };

  for (u32 modifiers : {btn::R | btn::X, btn::R | btn::X | btn::A}) {
    const u32 shortcut = modifiers | btn::DRight;
    expect_buttons(btn::R, btn::R);
    expect_buttons(modifiers, modifiers);
    expect_buttons(shortcut, btn::R);
    expect_buttons(shortcut, btn::R);
    expect_buttons(modifiers, modifiers);
    expect_buttons(shortcut, btn::R);
    if (modifiers & btn::A) {
      expect_buttons(shortcut & ~btn::A, btn::R);
      assert(!binds.triggered(app::Command::HssPushRight));
    }
    expect_buttons(btn::R, btn::R);
    expect_buttons(0, 0);
  }
}

void test_editor_menu_rows() {
  setup();
  HsStoreFeature f;
  auto& ms = app::menu_system();
  ms.reset();
  app::MenuBuilder root(ms, ms.root_page());
  f.on_menu(root);
  const auto page = root.submenu("link").submenu("scene interaction").submenu("HSS editor").page_id();
  const auto& items = ms.page(page)->items;
  const auto format = [](const auto& fn) {
    FixedString<128> line;
    auto out = line.sink();
    fn(out);
    return line;
  };

  const auto& point = std::get<app::DynamicValueData>(items[0].data);
  assert(format(point.format).view() == "< create >");
  point.on_change(1);
  assert(format(point.format).view() == "< rename >");
  point.on_change(1);
  assert(format(point.format).view() == "< delete >");
  point.on_change(1);
  assert(format(point.format).view() == "< create >");
  point.on_change(-1);
  assert(format(point.format).view() == "< delete >");

  constexpr std::array<std::string_view, 4> push_rows{
      "push:  Forward", "       Backward", "       Left", "       Right"};
  usize first_push = 0;
  while (first_push < items.size() && items[first_push].label != "forward")
    ++first_push;
  assert(items.size() - first_push > push_rows.size());
  for (usize i = 0; i < push_rows.size(); ++i) {
    const auto& row = items[first_push + i];
    const auto& button = std::get<app::ButtonsData>(row.data);
    assert(row.grid && button.n_parts == 1 && button.press);
    assert(format(button.text).view() == push_rows[i]);
  }
  const auto& step_row = items[first_push + push_rows.size()];
  assert(step_row.label == "step");
  assert(format(std::get<app::DynamicValueData>(step_row.data).format).view() == "< 1*10^0 >");
  ms.reset();
}

void test_editor_points() {
  using namespace features;
  static_assert(hss_editor_step(-10) == 1e-10 && hss_editor_step(1) == 10);
  static_assert(hss_editor_step(3) == 1000 && hss_editor_step(4) == 1000);

  using Direction = HssPushDirection;
  const auto forward = hss_editor_push({1, 2, 3}, 0.3, 0.4, 10, Direction::Forward);
  const auto backward = hss_editor_push({1, 2, 3}, 0.3, 0.4, 10, Direction::Backward);
  const auto left = hss_editor_push({1, 2, 3}, 0.3, 0.4, 10, Direction::Left);
  const auto right = hss_editor_push({1, 2, 3}, 0.3, 0.4, 10, Direction::Right);
  assert(forward && forward->x == 7 && forward->y == 2 && forward->z == 11);
  assert(backward && backward->x == -5 && backward->y == 2 && backward->z == -5);
  assert(left && left->x == 9 && left->y == 2 && left->z == -3);
  assert(right && right->x == -7 && right->y == 2 && right->z == 9);
  assert(!hss_editor_push({}, 0, 0, 10, Direction::Right));
  assert(!hss_editor_push({game::kMaxWorldCoord, 0, 0}, 1, 0, 10, Direction::Forward));

  HssPoints points{}, restored{};
  HssPoint point{.pos = {1e-10f, -0.0f, 123.456789f}};
  point.name.assign("Hook, upper ladder");
  assert(points.push_back(point));
  HssPointsFile file{};
  const usize len = encode_hss_points(points, file);
  assert(decode_hss_points(std::span{file}.first(len), restored));
  assert(restored.size() == 1 && restored[0].name.view() == point.name.view());
  assert(std::memcmp(&restored[0].pos, &point.pos, sizeof(Vec3)) == 0);
  assert(!decode_hss_points(std::span{file}.first(len - 1), restored));
  store_le(file.data() + kHssPointsHeader, std::numeric_limits<f32>::infinity());
  assert(!decode_hss_points(std::span{file}.first(len), restored));
  assert(restored.size() == 1 && restored[0].pos.x == point.pos.x);
}

void test_store(usize index) {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(index), other = weapon(1 - index);
  const uptr contacts = get<uptr>(w.bullet + 0xF0);
  put<u32>(contacts + 0xA0, 1); // empty list, storage still consumes the next shot
  f.on_frame(false);
  assert(f.have() == 0 && !action(f, kLoad)->read());
  expect_hud(f, false);
  action(f, kHit)->write(true);
  action(f, kLoad)->write(true);
  assert(action(f, kLoad)->read() && !action(f, kHit)->read());
  tick(f, w, true, 0);
  assert(mem.writes == 0 && f.read_state()->active && game_buttons() == 0);
  put(link + off::kActorPos, kAfter);
  tick(f, w, true, 2);
  assert(mem.writes == 0 && moves == 0 && game_buttons() == B);
  expect_hud(f, false);
  assert(game_buttons(A) == (A | B));
  tick(f, w, true, 2);  // still extending: no additional B press
  assert(game_buttons() == 0 && game_buttons(B) == B);
  tick(f, w, true, index ? 3 : 4);
  assert(mem.writes == 0 && game_buttons() == 0);
  tick(f, w, false, 0, true);
  assert(game_buttons() == 0);
  assert(moves == 1 && f.storage_held(w.key) && !f.storage_held(other.key));
  expect_hud(f, true, "X: -4.50   Y: 8.25   Z: 17.88");
  render::LogFrame log;
  render::tick_notices(log);
  assert(log.count && std::string_view(log.entries[0].text.data()) == "load HSS set  -4.50  8.25  17.88");
  for (uptr at : {w.rec + kRecTarget, w.cached + kRecTarget, w.hook + off::kActorPos,
                  w.bullet + 0x4C, w.bullet + 0x94, w.query + 0x4C})
    assert(dist_sq(get<Vec3>(at), kFeet) == 0);
  assert(get<u32>(w.rec + 0x48) == kEmpty && get<u32>(w.cached + 0x48) == kEmpty);
  assert(get<u32>(w.query + 0xD0) == kEmpty && get<u16>(w.query + 0x94) == 0);
  assert(get<u8>(w.rec + kRecReady) == 0 && get<u8>(w.rec + kRecActive) == 0);
  assert(dist_sq(get<Vec3>(other.rec + kRecTarget), kAim) == 0);
  assert(dist_sq(get<Vec3>(link + off::kActorPos), kAfter) == 0);
  f.on_frame(false);
  expect_hud(f, true, "X: -4.50   Y: 8.25   Z: 17.88", true, false);
  const auto s = f.read_state();
  assert(s && s->stored && !s->active && dist_sq(s->aim_pos, kFeet) == 0);
  // A shot using storage must never arm another one, including a miss.
  tick(f, w, true, 0);
  assert(mem.writes == 0 && !f.storage_held(w.key) && game_buttons() == 0);
  expect_hud(f, false);
  const auto before = render::notice_count();
  tick(f, w, true, index ? 2 : 3);
  assert(game_buttons() == 0);
  render::tick_notices(log);
  assert(log.count && std::string_view(log.entries[0].text.data()) ==
                          (index ? "HSS: normal flight" : "HSS: direct pull"));
  tick(f, w, true, 3);  // a late latch after flight is not a direct pull
  assert(render::notice_count() == before + 1);
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && f.have() == 0 && moves == 1);
  tick(f, w, true, 0);
  tick(f, w, true, 2);
  assert(game_buttons() == B);
  tick(f, w, false, 0, true);
  assert(game_buttons() == 0 && moves == 2 && dist_sq(get<Vec3>(w.rec + kRecTarget), kAfter) == 0);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");
}

void test_hud() {
  setup();
  HsStoreFeature f;
  const auto hook = weapon(1), other = weapon(0);
  assert(!action(f,"predict HSS wall","scene interaction"));
  const auto* coordinates=action(f,"show stored coordinates","scene interaction");
  assert(coordinates && !coordinates->read());
  const auto* display = action(f, "show HSS status", "scene interaction");
  assert(display && !display->read());
  assert(!action(f, "HSS predictor", "scene interaction")->read());
  assert(!action(f, "show hookshot hitbox", "scene interaction")->read());
  assert(!action(f, "show hookshot hook", "scene interaction")->read());
  assert(!action(f, kLoad)->read() && !action(f, kHit)->read());
  f.on_frame(false);
  expect_hud(f, false, {}, false);
  action(f,"show HSS status","scene interaction")->write(true);
  action(f,"show stored coordinates","scene interaction")->write(true);
  expect_hud(f, false);

  // A natural interruption, both force modes off. The actual contact differs from the aim.
  tick(f, hook, true, 0);
  arm_live(hook, kAfter);
  tick(f, hook, false, 0);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");
  // The child setting hides only the stored coordinates.
  action(f,"show stored coordinates","scene interaction")->write(false);
  assert(!f.show_status_coordinates);
  expect_hud(f,true);
  action(f,"show stored coordinates","scene interaction")->write(true);
  expect_hud(f,true,"X: 1.00   Y: 5.00   Z: -9.00");
  put(link + off::kActorPos, Vec3{123, 456, 789});
  tick(f, other, true, 2);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");
  action(f,"show HSS status","scene interaction")->write(false);
  expect_hud(f, false, {}, false);
  assert(f.storage_held(hook.key));
  action(f,"show HSS status","scene interaction")->write(true);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");
  tick(f, other, false, 0, true);

  // Save/restore can clear or replace storage with no shot transition.
  f.sync_storage_state(hook.key, false);
  expect_hud(f, false);
  put(hook.bullet + 0x4C, Vec3{});
  f.sync_storage_state(hook.key, true);
  expect_hud(f, true, "X: 0.00   Y: 0.00   Z: 0.00");
  put(hook.bullet + 0x4C, Vec3{0, std::numeric_limits<float>::quiet_NaN(), 0});
  f.on_frame(false);
  expect_hud(f, false, {}, true, std::nullopt, true);  // don't substitute aim for a corrupt position
  tick(f, hook, false, 0, true);
  expect_hud(f, false);
  put<u32>(buckets + 8, 0);
  put<u32>(buckets + 0x38 + 8, 0);
  f.on_frame(false);
  expect_hud(f, false);
  set_active_env({});
  expect_hud(f, false, {}, false);
}

void test_transition_probe() {
  setup();
  HsStoreFeature f;
  const auto w=weapon(1);
  arm_live(w,kAfter);
  mem.writes=0;
  f.on_frame(false);
  auto p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals.presence==HookshotRecordPresence::Present);
  assert(p.signals.rec==w.rec && p.signals.hook==w.hook &&
         p.signals.bullet==w.bullet && p.signals.body==w.body);
  assert(p.signals.active==0 && p.signals.ready==0 && p.signals.state==0 &&
         p.signals.flags==0x6a && p.signals.enabled==1 && p.signals.mode==2 &&
         p.signals.suppressed==true && p.signals.zero_velocity==true);
  assert(p.target && dist_sq(*p.target,kAim)==0);
  assert(p.bullet_pos && dist_sq(*p.bullet_pos,kAfter)==0);
  assert(f.have()==1 && !mem.writes);
  const auto before=p.signals;

  // Emulate a scene transition that disables/suppresses physics differently
  // while the record's storage bit and the stored bullet point remain intact.
  put(scene_slot,mem.base+0x1500);
  suppress(w.body,false);
  disable(w.bullet);
  mem.writes=0;
  f.on_frame(false);
  p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals.flags==0x6a && p.signals.enabled==0 &&
         p.signals.suppressed==false && p.signals.zero_velocity==true);
  assert(p.bullet_pos && dist_sq(*p.bullet_pos,kAfter)==0);
  assert(p.signals!=before && f.have()==0 && !mem.writes);

  // A missing controller during loading is not a clear storage flag.
  put<u32>(buckets+0x38+8,0);
  mem.writes=0;
  f.on_frame(false);
  p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals.presence==HookshotRecordPresence::Absent &&
         !p.signals.rec && !p.signals.flags && !p.signals.enabled && !mem.writes);
  put<u32>(buckets+0x38+8,1);
  arm_live(w,kAfter);
  mem.writes=0;
  f.on_frame(false);
  p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals==before && f.have()==1 && !mem.writes);

  // Distinguish failure to read a flag from a genuinely clear bit.
  mem.fail_read=w.rec+0xd9;
  p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals.rec==w.rec && !p.signals.flags && p.signals.enabled==1 && !mem.writes);
  mem.fail_read=0;
  put<u8>(w.rec+0xd9,0x4a);
  mem.writes=0;
  f.on_frame(false);
  p=read_hookshot_storage_probe(active_env(),w.key);
  assert(p.signals.flags==0x4a && p.signals.enabled==1 && f.have()==0 && !mem.writes);
  std::puts("test_hsstore: read-only HSS transition probe distinguishes persistent bit, missing record, suppression and actual clear");
}

void test_live_detection() {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(1);
  constexpr auto xyz = "X: 1.00   Y: 5.00   Z: -9.00";
  f.on_frame(false);
  tick(f, w, true, 0);
  tick(f, w, false, 0);  // former false positive: only idle seen but controller is disabled
  expect_hud(f, false);
  put<u8>(w.rec + 0xD9, 0x6A);
  tick(f, w, false, 0);
  expect_hud(f, false);
  enable(w.bullet);
  tick(f, w, false, 0);  // normal body is still active
  expect_hud(f, false);
  arm_live(w, kAfter);
  tick(f, w, false, 0);  // no setup edge: the live weapon alone identifies storage
  assert(f.storage_held(w.key) && f.read_state()->stored);
  expect_hud(f, true, xyz);
  put<u8>(w.rec + 0xD9, 0x4A);  // required flag missing
  tick(f, w, false, 0);
  expect_hud(f, false);
  arm_live(w, kAfter);
  put<u32>(w.bullet + 0xF8, 1);
  tick(f, w, false, 0);
  expect_hud(f, false);
  put<u32>(w.bullet + 0xF8, 2);
  put(w.bullet + 0x7C, Vec3{1,0,0});
  tick(f, w, false, 0);  // moving bullet
  expect_hud(f, false);
  put(w.bullet + 0x7C, Vec3{});
  tick(f, w, false, 4);
  expect_hud(f, false);
  tick(f, w, true, 2);
  tick(f, w, false, 0);  // flight seen before interruption, controller now stored
  expect_hud(f, true, xyz);
  disable(w.bullet);
  tick(f, w, false, 0);
  expect_hud(f, false);

  // Pending changes to body suppression take precedence over the applied flags.
  arm_live(w, kAfter);
  const uptr pending = w.rec + 0x2A00;
  put(w.body + 0x60, pending);
  put<u64>(pending + 0x100, 1ull << 19);
  tick(f, w, false, 0);
  expect_hud(f, false);
  put<u32>(pending + 0xF8, 1);
  suppress(w.body, false);
  tick(f, w, false, 0);
  expect_hud(f, true, xyz);
  const uptr vt = get<uptr>(w.bullet);
  put<uptr>(w.bullet, 0);
  tick(f, w, false, 0);
  expect_hud(f, false, {}, true, std::nullopt, true);
  assert(f.have() == -1 && !f.storage_held(w.key));
  put(w.bullet, vt);
  tick(f, w, false, 0);
  expect_hud(f, true, xyz);
  put<u32>(buckets + 0x38 + 8, 0);
  f.on_frame(false);
  expect_hud(f, false);
  put<u32>(buckets + 0x38 + 8, 1);
  mem.writes = 0;
  f.on_frame(false);
  expect_hud(f, true, xyz);
  assert(mem.writes == 0);

  // Missing controller offsets: preserve legacy detection and label contact unknown.
  build.hs_vt_bullet.reset();
  tick(f, w, false, 0, true);
  tick(f, w, true, 0);
  tick(f, w, false, 0);
  expect_hud(f, true, "X: 12.00   Y: 44.00   Z: 6.00");
  tick(f, w, true, 2);
  tick(f, w, false, 0);
  expect_hud(f, false);
}

void test_bad_sample() {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(1);
  f.on_frame(false);
  action(f, kLoad)->write(true);
  tick(f, w, true, 0);
  mem.fail_read = w.rec + kRecActive;
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && moves == 0 && game_buttons() == 0);
  expect_hud(f, false, {}, true, std::nullopt, true);
  mem.fail_read = 0;
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && moves == 0 && game_buttons() == 0);
  expect_hud(f, false);
}

void test_diagnostic_logging() {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(1);
  const auto toggle = [&]() { return action(f, "storage transition logs", "HSS diagnostic logging"); };
  assert(toggle() && !f.log_transitions && !f.log_aim && !f.log_contact && !f.log_native && !f.log_accuracy);

  static unsigned detail, contact, obtained, consumed;
  detail = contact = obtained = consumed = 0;
  test::fake_log().printed = [](std::string_view line) noexcept {
    if (line.starts_with("HSS transition:") || line.starts_with("HSS live:") ||
        line.starts_with("HSS aim:")) ++detail;
    if (line.starts_with("HSS contact: hookshot no")) ++contact;
    if (line.starts_with("hs storage: hookshot on at")) ++obtained;
    if (line.starts_with("hs storage: hookshot off")) ++consumed;
  };
  tick(f, w, false, 0, true);
  arm_live(w, kAfter);
  const auto set = get<uptr>(w.bullet + 0xF0);
  put<u32>(set + 0xA0, 1);
  put<u32>(set + 8, 0);
  tick(f, w, false, 0);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00", true, false);
  assert(detail == 0 && contact == 1 && obtained == 1);
  tick(f, w, false, 0);
  assert(detail == 0 && contact == 1);

  toggle()->write(true);
  assert(f.log_transitions && !f.log_aim && !f.log_contact && !f.log_native && !f.log_accuracy);
  tick(f, w, false, 0);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00", true, false);
  assert(detail > 0 && contact == 1);

  toggle()->write(false);
  assert(!f.log_accuracy && !f.log_transitions && !f.log_contact && !f.log_aim && !f.log_native);
  const auto previous = detail;
  tick(f, w, true, 2);
  assert(!f.storage_held(w.key) && detail == previous && consumed == 1);
  test::fake_log().printed = nullptr;
  std::puts("test_hsstore: diagnostic logging is opt-in, preserves storage and logs contact edges");
}

void test_accuracy_logging() {
  setup();
  HsStoreFeature f;
  f.show_status=true;
  const auto w=weapon(1);
  static unsigned starts,ends,marks,aborts,verbose;
  starts=ends=marks=aborts=verbose=0;
  test::fake_log().printed=[](std::string_view line) noexcept {
    if (line.starts_with("HSS accuracy: START")) {
      ++starts;
      if (starts==2) {
        assert(line.find("previous=1")!=std::string_view::npos);
        assert(line.find("held=yes contact=no")!=std::string_view::npos);
      }
    }
    if (line.starts_with("HSS accuracy: HUD") && starts==2)
      assert(line.find("held=yes contact=no")!=std::string_view::npos);
    if (line.starts_with("HSS accuracy: PREDICT"))
      assert(line.find("contact=unavailable")!=std::string_view::npos);
    if (line.starts_with("HSS accuracy: END")) {
      ++ends;
      if (ends==1) assert(line.find("held=yes")!=std::string_view::npos);
      if (ends==2) assert(line.find("path=normal_flight")!=std::string_view::npos);
    }
    if (line.starts_with("HSS accuracy: OBSERVED")) {
      ++marks;
      assert(line.find("id=2 contact=no")!=std::string_view::npos);
    }
    if (line.starts_with("HSS accuracy: ABORT")) ++aborts;
    if (line.starts_with("HSS transition:") || line.starts_with("HSS live:") ||
        line.starts_with("HSS aim:")) ++verbose;
  };
  auto toggle=[&](bool on) {
    action(f,"accuracy trials","HSS diagnostic logging")->write(on);
  };
  auto mark=[&]() {
    auto& ms=app::menu_system();
    ms.reset();
    app::MenuBuilder root(ms,ms.root_page());
    f.on_menu(root);
    const auto page=root.submenu("link").submenu("scene interaction")
        .submenu("HSS diagnostic logging").submenu("mark last accuracy shot").page_id();
    for (const auto& item:ms.page(page)->items)
      if (item.label=="observed no contact") {
        std::get<app::ActionData>(item.data).fn();
        return;
      }
    assert(false);
  };
  tick(f,w,false,0,true);
  toggle(true);
  tick(f,w,true,0);
  arm_live(w,kAfter);
  const auto set=get<uptr>(w.bullet+0xF0);
  put<u32>(set+0xA0,1);
  put<u32>(set+8,0);
  tick(f,w,false,0);
  assert(starts==1 && ends==1 && f.storage_held(w.key));
  // No contact on the display is not evidence that storage is absent.
  tick(f,w,true,2);
  tick(f,w,true,3); // a subsequent ordinary pull must not count as direct
  tick(f,w,false,0,true);
  assert(starts==2 && ends==2);
  mark();
  assert(marks==1 && verbose==0 && mem.writes==0);
  tick(f,w,true,0);
  mark(); // no older trial can be labeled while a new shot is in progress
  assert(marks==1);
  toggle(false);
  assert(aborts==1);
  tick(f,w,false,0,true);
  assert(ends==2);
  test::fake_log().printed=nullptr;
  std::puts("test_hsstore: accuracy trial IDs, first path, manual observation, quiet logging and cancellation");
}

// Model the real log sequence without enabling verbose logging, touching
// native physics or using Force Load HSS. The mocked GameData keys match
// the two loading flags in the user's Goron City traces.
struct SaveLoadFlags {
  uptr objects=mem.base+0x1800;
  void setup() {
    const uptr mgr=mem.base+0x1600,table=mem.base+0x1900;
    build.gd_mgr_ptr.value=0x110;
    put(mem.base+0x110,mem.base+0x118);
    put(mem.base+0x118,mgr);
    put(mgr+kGdBoolType,GdTypeEntry{mem.base+build.vt_bool_type,2,0,objects,table,0,8});
    const std::array keys{field::kIsLoadingBanc.hash,murmur3("System_IsSaveLoading")};
    for (u32 i=0;i<keys.size();++i) {
      u32 slot=keys[i]%8;
      while (get<u32>(table+8*slot)) slot=(slot+1)%8;
      put(table+8*slot,std::array<u32,2>{keys[i],i});
    }
    set(false,false);
  }
  void set(bool banc,bool save) {
    put<u8>(objects+0x16,banc);
    put<u8>(objects+0x18+0x16,save);
  }
};

void test_legitimate_load_hss(usize index,bool stale_velocity) {
  setup();
  SaveLoadFlags load;
  load.setup();
  HsStoreFeature f;
  f.show_status=true;
  f.show_status_coordinates=true;
  const auto w=weapon(index);
  assert(!f.log_accuracy && !f.log_transitions && !f.log_contact && !f.log_aim && !f.log_native);
  f.on_frame(false);
  // Cold normal reload and an ordinary flight are not storage, even
  // if the record later retains the normal 0x20 storage permission bit.
  load.set(true,false);
  tick(f,w,false,0,true);
  expect_hud(f,false);
  load.set(false,true);
  tick(f,w,false,0,true);
  expect_hud(f,false);
  load.set(false,false);
  tick(f,w,false,0,true);
  tick(f,w,true,0,true);
  tick(f,w,true,2);
  tick(f,w,false,0,true);
  expect_hud(f,false);

  // The two-frame interrupted reload: state 0 -> 1 -> idle, no flight,
  // ready=0, enabled/suppressed at the feet. Later the game clears stale
  // velocity and sets ready=1 in the same update (log f6372/f7822).
  put<u8>(w.rec+0xd9,0x2a);
  tick(f,w,true,0,true);
  load.set(true,false);
  arm_live(w,kFeet);
  put<u8>(w.rec+0xd9,0x2a);
  if (stale_velocity) put(w.bullet+0x7c,Vec3{-85.38506f,-7.24731f,17.66659f});
  const auto set=get<uptr>(w.bullet+0xf0);
  put<u32>(set+0xa0,1);
  put<u32>(set+8,0);
  tick(f,w,true,1,true);
  tick(f,w,false,0,false);
  const auto candidate=read_hookshot_load_candidate(active_env(),w.rec);
  assert(candidate && candidate->bullet==w.bullet && dist_sq(candidate->pos,kFeet)==0);
  if (stale_velocity)
    expect_hud(f,false,{},true,std::nullopt,true);
  else
    expect_hud(f,true,"X: -4.50   Y: 8.25   Z: 17.88",true,false);
  assert(mem.writes==0);
  load.set(false,true);
  tick(f,w,false,0,false);
  assert(mem.writes==0);
  if (stale_velocity) {
    // Seeing the save flag is not the same as completion. Even a
    // stationary, ready controller cannot be promoted while it is set.
    put(w.bullet+0x7c,Vec3{});
    tick(f,w,false,0,true);
    expect_hud(f,false,{},true,std::nullopt,true);
    put(w.bullet+0x7c,Vec3{-85.38506f,-7.24731f,17.66659f});
  }
  load.set(false,false);
  tick(f,w,false,0,false);
  // Save teleports Link elsewhere, storage remains at the old point.
  put(link+off::kActorPos,kAfter);
  if (stale_velocity) {
    // Ready by itself, even when the handshake has completed, cannot
    // confirm a nonzero velocity.
    tick(f,w,false,0,true);
    expect_hud(f,false,{},true,std::nullopt,true);
    assert(!f.storage_held(w.key));
  }
  put(w.bullet+0x7c,Vec3{});
  const auto entry=w.rec+0x2700,pair=w.rec+0x2800;
  put<u32>(set+8,1);
  put(set+0x28,entry);
  put(entry,pair);
  put<u32>(pair+0x44,0);
  tick(f,w,false,0,true);
  expect_hud(f,true,"X: -4.50   Y: 8.25   Z: 17.88",true,true,false,false);
  assert(f.storage_held(w.key) && mem.writes==0);
  // The next update must still read live contact using confirmed
  // continuity, not the now-cleared provisional record.
  put<u32>(pair+0x44,0x1100);
  tick(f,w,false,0,true);
  expect_hud(f,true,"X: -4.50   Y: 8.25   Z: 17.88",true,true,false,true);
  tick(f,w,true,0,true);
  assert(!f.storage_held(w.key));
  disable(w.bullet);
  suppress(w.body,false);
  tick(f,w,true,2);
  tick(f,w,false,0,true);
  expect_hud(f,false);
  assert(mem.writes==0 && moves==0);
}

void test_water_storage_contact() {
  setup();
  HsStoreFeature f;
  f.show_status=true;
  const auto w=weapon(0);
  const auto set=get<uptr>(w.bullet+0xf0);
  const auto entry=w.rec+0x2700, pair=w.rec+0x2800, wall_pair=pair+0x80,
      target=w.rec+0x2a00, shape=w.rec+0x2c00, material=w.rec+0x2d00;
  // Observed live water contact: type-11 shape, flags 0x440, key 0,
  // material 28. No additional native calls or live state writes.
  put<u32>(set+0xa0,1); put<u32>(set+8,1); put(set+0x28,entry);
  put(entry,pair); put<u8>(entry+8,1);
  put(pair+0x38,std::array<u32,4>{28,0,0,0});
  put<u32>(pair+0x4c,0); put<u16>(pair+0x5c,0x801);
  put(pair+0x68,target);
  put(target+0x28,shape); put<u32>(target+0x70,0x440);
  put<uptr>(target+0x108,0);
  put(shape,mem.base+kHssWaterShapeVt); put(shape+8,material);
  put(material,std::array<u32,4>{28,0,0,0});
  tick(f,w,true,0);
  arm_live(w,kAfter);
  tick(f,w,false,0);
  expect_hud(f,true,{},true,false);
  assert(f.storage_held(w.key) && mem.writes==0);
  put<u32>(set+8,2); put(entry+0x10,wall_pair);
  put<u32>(wall_pair+0x44,0x1000);
  tick(f,w,false,0);
  expect_hud(f,true,{},true,true,false,true);
  put<u32>(wall_pair+0x44,0);
  tick(f,w,false,0);
  expect_hud(f,true,{},true,true,false,false);
  // A solid body with Water material, but without the volume shape,
  // must not be silently removed from the contact display.
  put<u32>(set+8,1); put(shape,mem.base+0x4bcc908);
  tick(f,w,false,0);
  expect_hud(f,true,{},true,true,false,false);
  assert(mem.writes==0);
  std::puts("test_hsstore: water volume only, water plus hookable or clank, ordinary material retained");
}

enum class RejectLegitimateLoad { NoSave, NormalFlight, WrongPoint, Moved, Disabled, Scene, Restore, Timeout };

void test_legitimate_load_rejection(RejectLegitimateLoad why) {
  setup();
  SaveLoadFlags load;
  load.setup();
  HsStoreFeature f;
  f.show_status=true;
  const auto w=weapon(1);
  f.on_frame(false);
  tick(f,w,true,0,true);
  if (why==RejectLegitimateLoad::NormalFlight) tick(f,w,true,2);
  load.set(true,false);
  arm_live(w,why==RejectLegitimateLoad::WrongPoint?kAfter:kFeet);
  put(w.bullet+0x7c,Vec3{20,0,0});
  put<u8>(w.rec+0xd9,0x2a);
  tick(f,w,true,1,true);
  tick(f,w,false,0,false);
  if (why!=RejectLegitimateLoad::NoSave && why!=RejectLegitimateLoad::Timeout) {
    load.set(false,true);
    tick(f,w,false,0,false);
  }
  load.set(false,false);
  if (why==RejectLegitimateLoad::Moved) {
    put(w.bullet+0x4c,kAfter);
    tick(f,w,false,0,true);
    put(w.bullet+0x4c,kFeet);
  } else if (why==RejectLegitimateLoad::Disabled) {
    disable(w.bullet);
    tick(f,w,false,0,true);
    enable(w.bullet);
  } else if (why==RejectLegitimateLoad::Scene) {
    put(scene_slot,mem.base+0x1500);
  } else if (why==RejectLegitimateLoad::Restore) {
    f.sync_storage_state(w.key,false);
  } else if (why==RejectLegitimateLoad::Timeout) {
    for (int i=0;i<125;++i) tick(f,w,false,0,false);
    load.set(false,true);
    tick(f,w,false,0,false);
    load.set(false,false);
  }
  put(w.bullet+0x7c,Vec3{});
  tick(f,w,false,0,true);
  assert(!f.storage_held(w.key) && mem.writes==0 && moves==0);
  // The no-save candidate remains provisional until its timeout; the
  // others must be discarded immediately.
  if (why==RejectLegitimateLoad::NoSave)
    for (int i=0;i<125;++i) tick(f,w,false,0,true);
  expect_hud(f,false);
}

void test_live_contacts(usize index) {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(index), other = weapon(1 - index);
  const uptr set = get<uptr>(w.bullet + 0xF0);
  const uptr entries = w.rec + 0x2700, pair = w.rec + 0x2800;
  arm_live(w, kAfter);
  put<u8>(other.rec + kRecReady, 1);
  const auto check = [&](std::optional<bool> expected, std::optional<bool> hookable = std::nullopt) {
    const auto before = mem.writes;
    f.on_frame(false);
    expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00", true, expected, false, hookable);
    assert(mem.writes == before && f.storage_held(w.key) && !f.storage_held(other.key));
  };
  check(std::nullopt); // unknown contact mode
  for (const u32 mode : {1u, 2u}) {
    put(set + 0xA0, mode);
    const uptr count = set + (mode == 1 ? 8 : 0xC);
    const uptr data = set + (mode == 1 ? 0x28 : 0x38);
    put<u32>(count, 0);
    check(false);
    put<u32>(count, 2);
    check(std::nullopt);
    put(data, entries);
    put<uptr>(entries + 0x10, 0);
    check(std::nullopt); // no readable contact pair
    put(entries + 0x10, pair);
    check(true);
    put<u32>(count, 257);
    check(std::nullopt);
    put<u32>(count, 0);
    check(false);
  }
  put<u8>(set + 0xA4, 1);
  const uptr head = set + 0x60;
  put(head + 8, head);
  put<u32>(set + 0x74, 0x20);
  check(false);
  put(head + 8, entries + 0x20);
  put(entries, pair);
  put(entries + 0x28, entries + 0x60);
  put(entries + 0x40, pair);
  put(entries + 0x68, head);
  check(true, false);  // zero flags: clank
  put<u32>(pair + 0x44, 0x100u);
  check(true, true);
  put<u32>(pair + 0x44, 0x1000u);
  check(true, true);
  // Same native controller and point, ready changes during an area load.
  // This must report fresh hookable/clank/no rather than old cached contact.
  put<u8>(w.rec+kRecReady,1);
  check(true,true);
  put<u32>(pair+0x44,0);
  check(true,false);
  put(head+8,head);
  check(false);
  put(head+8,entries+0x20);
  put<u32>(pair+0x44,0x1000u);
  check(true,true);
  // A changed stored point with ready set is not confirmed by continuity.
  put(w.bullet+0x4c,kFeet);
  f.on_frame(false);
  assert(f.have()!=1);
  put(w.bullet+0x4c,kAfter);
  check(true,true);
  // Return to idle-ready=0 for the explicit restore test below.
  put<u8>(w.rec+kRecReady,0);
  f.show_status_coordinates=false;
  expect_hud(f,true,{},true,true,false,true); // contact still classified
  f.show_status_coordinates=true;
  put(entries + 0x68, entries + 0x20);  // cycle
  check(std::nullopt);
  put(entries + 0x68, head);
  put<u32>(set + 0x74, 0x408);
  check(std::nullopt);
  put<u32>(set + 0x74, 0x20);
  put<uptr>(w.bullet + 0xF0, 0);
  check(std::nullopt);
  put(w.bullet + 0xF0, set);
  check(true, true);
  f.sync_storage_state(w.key, true);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");  // wait for physics to refresh
  put(head + 8, head);
  check(false);
  action(f, kLoad)->write(true);
  tick(f, w, true, 0);
  tick(f, w, true, 2);
  assert(game_buttons() == 0);  // empty contact set does not re-arm Quick Cancel
  tick(f, w, false, 0, true);
  assert(moves == 0);
  expect_hud(f, false);
}

void test_cancel_window() {
  setup();
  HsStoreFeature f;
  const auto w = weapon(1);
  f.on_frame(false);
  action(f, kLoad)->write(true);
  // An immediate latch never presents an outward frame. Don't cancel the pull or the return.
  tick(f, w, true, 0);
  tick(f, w, true, 3);
  assert(game_buttons() == 0);
  tick(f, w, true, 4);
  assert(game_buttons() == 0);
  tick(f, w, false, 0, true);
  assert(f.storage_held(w.key) && game_buttons() == 0);
  tick(f, w, true, 2);
  assert(game_buttons() == 0);  // storage was used, even though the hook flew
  tick(f, w, false, 0, true);

  // No queued B can escape into a menu or the frame after a shot.
  arb.block_game = true;
  tick(f, w, true, 2);
  assert(arb.test_buttons == 0);
  arb.block_game = false;
  tick(f, w, true, 4);
  assert(game_buttons() == 0);
  tick(f, w, false, 0, true);
  assert(game_buttons() == 0 && moves == 2);
}

void test_contacts_after_paused_edit() {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(1);
  const uptr mgr = mem.base + 0x1600, object = mem.base + 0x1800, table = mem.base + 0x1900;
  build.gd_mgr_ptr.value = 0x110;
  put(mem.base + 0x110, mem.base + 0x118);
  put(mem.base + 0x118, mgr);
  put(mgr + kGdBoolType, GdTypeEntry{mem.base + build.vt_bool_type, 1, 0, object, table, 0, 1});
  put(table, murmur3("Sequence_IsPause"));
  put<u8>(object + 0x16, 1);

  const uptr set = get<uptr>(w.bullet + 0xF0);
  const uptr entries = w.rec + 0x2700, pair = w.rec + 0x2800;
  arm_live(w, kAfter);
  put<u32>(set + 0xA0, 1);
  put<u32>(set + 8, 1);
  put(set + 0x28, entries);
  put(entries, pair);
  put<u32>(pair + 0x44, 0x100u);
  f.on_frame(false);
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00", true, true, false, true);

  static render::UiFrame ui;
  const auto expect_pending = [&] {
    f.on_ui_frame(ui);
    assert(ui.hss.stored && ui.hss.contact_pending && !ui.hss.contact && !ui.hss.hookable);
    assert(ui.hss.contact_label() == "Contact: pending" && ui.hss.contact_rgb() == render::HssFrame::kAmber);
    assert(std::string_view(ui.hss.coords.data()) == "X: 12.00   Y: 44.00   Z: 6.00");
  };
  assert(f.set_storage_at(kAim, w.key));
  expect_pending();
  f.on_frame(false);  // a previous contact is still present
  expect_pending();
  put<u32>(set + 8, 0);
  f.on_frame(false);  // an empty list while paused is also unverified
  expect_pending();

  put<u8>(object + 0x16, 0);
  f.on_frame(false);  // pause clears before the new contact is observed
  expect_pending();
  put<u32>(set + 8, 1);
  put<u32>(pair + 0x44, 0);
  f.on_frame(false);
  expect_hud(f, true, "X: 12.00   Y: 44.00   Z: 6.00", true, true, false, false);
  put<u32>(set + 8, 0);
  f.on_frame(false);
  expect_hud(f, true, "X: 12.00   Y: 44.00   Z: 6.00", true, false);
}

void test_pause_and_release() {
  setup();
  HsStoreFeature f;
  const auto w = weapon(0);
  f.on_frame(false);
  action(f, kLoad)->write(true);
  const uptr mgr = mem.base + 0x1600, object = mem.base + 0x1800, table = mem.base + 0x1900;
  build.gd_mgr_ptr.value = 0x110;
  put(mem.base + 0x110, mem.base + 0x118);
  put(mem.base + 0x118, mgr);
  put(mgr + kGdBoolType, GdTypeEntry{mem.base + build.vt_bool_type, 1, 0, object, table, 0, 1});
  put<u8>(object + 0x16, 1);
  for (const u32 field : {murmur3("Sequence_IsPreGamePause"), murmur3("Sequence_IsPause")}) {
    put(table, field);
    tick(f, w, true, 2);
    assert(!arb.test_buttons);
  }
  put<u8>(object + 0x16, 0);
  arb.freecam_game = true;
  tick(f, w, true, 2);
  assert(!arb.test_buttons);
  arb.freecam_game = false;
  arb.hold_game = true;
  tick(f, w, true, 2);
  assert(!arb.test_buttons);
  arb.hold_game = false;
  arb.test_buttons = A;
  tick(f, w, true, 2);
  assert(game_buttons() == (A | B));
  action(f, kLoad)->write(false);
  tick(f, w, true, 2);
  assert(game_buttons() == A && game_buttons(B) == (A | B));
  tick(f, w, false, 0, true);
  assert(moves == 0 && game_buttons() == A);
}

enum class Cancel { Disabled, Switched, Restore, Scene, Missing, BadFeet, NoBullet, LateToggle };

void test_cancel(Cancel how) {
  setup();
  HsStoreFeature f;
  const auto w = weapon(1);
  f.on_frame(false);
  if (how != Cancel::LateToggle)
    action(f, kLoad)->write(true);
  if (how == Cancel::BadFeet)
    put(link + off::kActorPos, Vec3{0, std::numeric_limits<float>::quiet_NaN(), 0});
  tick(f, w, true, 0);
  tick(f, w, true, 2);
  switch (how) {
    case Cancel::Disabled: action(f, kLoad)->write(false); break;
    case Cancel::Switched:
      action(f, kHit)->write(true);
      assert(!action(f, kLoad)->read());
      break;
    case Cancel::Restore: f.sync_storage_state(w.key, false); break;
    case Cancel::Scene: put(scene_slot, mem.base + 0x1500); break;
    case Cancel::Missing:
      put<u32>(buckets + 0x38 + 8, 0);
      f.on_frame(false);
      put<u32>(buckets + 0x38 + 8, 1);
      break;
    case Cancel::BadFeet: put(link + off::kActorPos, kAfter); break;
    case Cancel::NoBullet: put<uptr>(w.bullet, 0); break;
    case Cancel::LateToggle: action(f, kLoad)->write(true); break;
  }
  tick(f, w, false, 0, true);
  assert(moves == 0 && mem.writes == 0 && f.have() == 0 && game_buttons() == 0);
  assert(dist_sq(get<Vec3>(w.rec + kRecTarget), kAim) == 0);
}

void test_aim_estimate() {
  // Original calibration regression fixtures: all 21 samples from seven
  // Fire Temple groups, including the steep-up samples used by the fallback.
  struct Sample {
    Vec3 feet;
    std::array<f64, 3> eye, at;
    Vec3 bone, stored;
  };
  constexpr Sample samples[] = {
    {{86.841800f, 141.125000f, -1.792800f}, {86.465160, 143.098070, 2.327910}, {86.640480, 142.954990, -1.765840}, {86.820091f, 142.242126f, -2.310337f}, {86.773800f, 142.166700f, -2.395700f}},
    {{86.816800f, 141.125000f, -1.795000f}, {86.410190, 143.098080, 2.322840}, {86.615260, 142.955000, -1.769530}, {86.796677f, 142.223495f, -2.314668f}, {86.752800f, 142.166000f, -2.398400f}},
    {{86.849800f, 141.125000f, -1.792900f}, {86.462120, 143.098600, 2.327790}, {86.648320, 142.955520, -1.765480}, {86.826736f, 142.230392f, -2.310855f}, {86.783000f, 142.168800f, -2.395900f}},
    {{86.850000f, 141.125000f, -1.791800f}, {86.656930, 141.261490, -0.978030}, {86.655670, 142.955020, -1.126190}, {86.708664f, 142.682465f, -1.710039f}, {86.812200f, 142.754700f, -1.828700f}},
    {{86.839300f, 141.125000f, -1.788900f}, {86.633180, 141.261470, -0.978390}, {86.634290, 142.955000, -1.126550}, {86.699539f, 142.684036f, -1.715400f}, {86.805900f, 142.756400f, -1.827800f}},
    {{86.836600f, 141.125000f, -1.792100f}, {86.638080, 141.261490, -0.979660}, {86.637810, 142.955020, -1.127820}, {86.690018f, 142.683182f, -1.713278f}, {86.797700f, 142.755000f, -1.828700f}},
    {{86.823400f, 141.125000f, -1.791400f}, {86.599660, 146.807720, -0.850040}, {86.634950, 142.954990, -2.251880}, {86.735970f, 141.549713f, -2.261123f}, {86.731500f, 141.410300f, -2.315600f}},
    {{86.828600f, 141.125000f, -1.793100f}, {86.619290, 146.807750, -0.848430}, {86.633160, 142.955020, -2.250640}, {86.737038f, 141.546478f, -2.266143f}, {86.727400f, 141.411400f, -2.317100f}},
    {{86.846700f, 141.125000f, -1.792400f}, {86.611190, 146.807750, -0.853900}, {86.663940, 142.955020, -2.255190}, {86.764671f, 141.537659f, -2.264753f}, {86.760300f, 141.410900f, -2.318500f}},
    {{86.823200f, 141.125000f, -1.762200f}, {89.049710, 142.939320, -1.791620}, {86.839170, 142.766980, -1.656940}, {86.253647f, 142.160370f, -1.586426f}, {86.081500f, 142.072300f, -1.639600f}},
    {{86.825200f, 141.125000f, -1.783900f}, {89.122090, 142.870210, -1.753790}, {86.846410, 142.772750, -1.675640}, {86.255905f, 142.169220f, -1.619354f}, {86.085400f, 142.099400f, -1.681900f}},
    {{86.814100f, 141.125000f, -1.791800f}, {89.282050, 142.795530, -1.776850}, {86.847320, 142.788350, -1.676190}, {86.255859f, 142.201797f, -1.623256f}, {86.082100f, 142.129500f, -1.683900f}},
    {{86.827400f, 141.125000f, -1.794000f}, {85.502400, 142.647320, -1.813580}, {86.807060, 142.677640, -1.855440}, {87.388298f, 142.210297f, -1.952463f}, {87.558100f, 142.140600f, -1.891700f}},
    {{86.843900f, 141.125000f, -1.791100f}, {85.451050, 142.694530, -1.821790}, {86.827640, 142.681030, -1.854310}, {87.415024f, 142.189301f, -1.944329f}, {87.581400f, 142.116400f, -1.882800f}},
    {{86.844300f, 141.125000f, -1.790200f}, {85.550830, 142.752440, -1.874620}, {86.838020, 142.673050, -1.849810}, {87.432350f, 142.155762f, -1.917685f}, {87.592900f, 142.077700f, -1.849500f}},
    {{86.819200f, 141.125000f, -1.792800f}, {86.653940, 141.614170, -0.108730}, {86.627140, 142.954990, -1.407210}, {86.760307f, 142.569855f, -1.915636f}, {86.722700f, 142.565000f, -2.008900f}},
    {{86.832900f, 141.125000f, -1.793800f}, {86.559720, 141.663510, 0.019120}, {86.619060, 142.955020, -1.454540}, {86.788681f, 142.549072f, -1.975196f}, {86.750100f, 142.538000f, -2.065600f}},
    {{86.842700f, 141.125000f, -1.790600f}, {86.582160, 141.700040, 0.134730}, {86.632600, 142.955020, -1.472870}, {86.798645f, 142.534561f, -2.005357f}, {86.758200f, 142.517900f, -2.096000f}},
    {{86.830200f, 141.125000f, -1.792000f}, {86.664080, 145.520520, 1.178510}, {86.627590, 142.955030, -2.019440}, {86.769669f, 141.848923f, -2.377889f}, {86.726000f, 141.751200f, -2.432500f}},
    {{86.815100f, 141.125000f, -1.792300f}, {86.483550, 145.381300, 1.289570}, {86.624330, 142.955080, -2.012490}, {86.789078f, 141.890213f, -2.379039f}, {86.746400f, 141.780100f, -2.441500f}},
    {{86.853100f, 141.125000f, -1.784500f}, {86.627610, 145.383090, 1.305920}, {86.654820, 142.955280, -1.997860}, {86.806458f, 141.876663f, -2.370415f}, {86.761000f, 141.777300f, -2.429500f}},
  };
  const auto estimate_error = [](const Sample& s) {
    game::CameraPose camera{};
    camera.eye = s.eye;
    camera.at = s.at;
    std::array<f32, 12> bone{};
    bone[3] = s.bone.x; bone[7] = s.bone.y; bone[11] = s.bone.z;
    const auto point = estimate_hookshot_storage_point(s.feet, camera, bone);
    assert(point);
    return dist(*point, s.stored);
  };
  for (usize i = 0; i < std::size(samples); ++i) {
    const f32 error = estimate_error(samples[i]);
    // The three nearly vertical upward poses must still use the previous
    // fit. The other original calibration samples remain within 2.6 cm.
    assert(error < ((i >= 3 && i <= 5) ? 0.023f : 0.026f));
  }
  // Independent validation: all 61 complete estimates in the 09:58:34 log,
  // including the second wall. These were NOT used to fit the coefficients.
  constexpr Sample validation[] = {
    {{86.8366f, 141.1250f, -1.7910f}, {86.39306, 142.73346, 2.08188}, {86.63235, 142.95505, -1.72961}, {86.822517f, 142.285309f, -2.287107f}, {86.7785f, 142.2235f, -2.3722f}},
    {{86.8428f, 141.1250f, -1.7948f}, {86.57978, 142.61374, 1.94395}, {86.64124, 142.95822, -1.70326}, {86.804192f, 142.302734f, -2.274036f}, {86.7582f, 142.2452f, -2.3614f}},
    {{86.8331f, 141.1250f, -1.7871f}, {86.35130, 143.09807, 2.32261}, {86.63115, 142.95499, -1.76533}, {86.824280f, 142.234375f, -2.307581f}, {86.7784f, 142.1623f, -2.3922f}},
    {{86.8292f, 141.1250f, -1.8011f}, {87.43882, 142.79713, 2.12812}, {86.64734, 142.95685, -1.69153}, {86.682503f, 142.271744f, -2.277162f}, {86.6190f, 142.2134f, -2.3518f}},
    {{86.8325f, 141.1250f, -1.7921f}, {86.35012, 143.09962, 2.32059}, {86.63029, 142.95654, -1.76733}, {86.821747f, 142.239410f, -2.311558f}, {86.7796f, 142.1717f, -2.3969f}},
    {{86.8336f, 141.1250f, -1.7943f}, {86.49881, 143.08904, 2.33169}, {86.63248, 142.95523, -1.76394}, {86.805023f, 142.238327f, -2.311511f}, {86.7592f, 142.1701f, -2.3961f}},
    {{86.8529f, 141.1250f, -1.7988f}, {87.35907, 142.83751, 2.19299}, {86.66730, 142.95697, -1.69855}, {86.719894f, 142.271851f, -2.282332f}, {86.6580f, 142.2087f, -2.3578f}},
    {{86.8144f, 141.1250f, -1.8022f}, {87.24928, 142.73874, 2.08037}, {86.62955, 142.95833, -1.69072}, {86.691208f, 142.288330f, -2.278711f}, {86.6300f, 142.2261f, -2.3562f}},
    {{86.8515f, 141.1250f, -1.7920f}, {89.53825, 143.08607, 1.35809}, {86.73140, 142.95538, -1.62762}, {86.447647f, 142.219376f, -2.138591f}, {86.3595f, 142.1633f, -2.1791f}},
    {{86.8222f, 141.1250f, -1.7945f}, {90.24918, 143.06606, 0.53377}, {86.75162, 142.95558, -1.60278}, {86.322144f, 142.219528f, -2.013173f}, {86.2202f, 142.1554f, -2.0515f}},
    {{86.8385f, 141.1250f, -1.7931f}, {83.72163, 142.29446, -0.76998}, {86.63821, 142.95509, -1.92871}, {87.242218f, 142.361633f, -2.047727f}, {87.3628f, 142.3033f, -2.1036f}},
    {{86.8286f, 141.1250f, -1.7916f}, {83.92041, 142.11075, -1.26495}, {86.61280, 142.95502, -1.94351}, {87.237122f, 142.387741f, -2.036601f}, {87.4161f, 142.3522f, -2.0331f}},
    {{86.8307f, 141.1250f, -1.7920f}, {85.67682, 141.60820, -0.57658}, {86.43988, 142.95502, -1.60187}, {86.856339f, 142.573776f, -1.929101f}, {86.8878f, 142.5746f, -2.0250f}},
    {{87.1628f, 141.1250f, 0.7000f}, {85.28465, 143.25665, 4.35935}, {86.97265, 142.95499, 0.63515}, {87.268143f, 142.189804f, 0.123757f}, {87.3972f, 142.0960f, -0.0117f}},
    {{86.8291f, 141.1250f, -1.7933f}, {85.27898, 141.75838, -0.35119}, {86.48602, 142.95505, -1.70854}, {86.960220f, 142.512268f, -2.023154f}, {86.9995f, 142.4877f, -2.1261f}},
    {{86.8517f, 141.1250f, -1.7845f}, {85.87749, 141.51685, -0.70085}, {86.43401, 142.95502, -1.52390}, {86.809570f, 142.596573f, -1.846871f}, {86.8442f, 142.6152f, -1.9403f}},
    {{86.8487f, 141.1250f, -1.7960f}, {85.66025, 141.66653, -0.38821}, {86.48984, 142.95502, -1.62093}, {86.902863f, 142.552032f, -1.972734f}, {86.9271f, 142.5402f, -2.0782f}},
    {{86.8392f, 141.1250f, -1.7913f}, {89.85362, 143.30420, 0.99465}, {86.72204, 142.95502, -1.62856}, {86.379517f, 142.191711f, -2.090021f}, {86.2888f, 142.1271f, -2.1310f}},
    {{86.8085f, 141.1250f, -1.7854f}, {89.90472, 143.15347, 0.94781}, {86.70696, 142.95502, -1.61050}, {86.349312f, 142.221329f, -2.065320f}, {86.2538f, 142.1480f, -2.1110f}},
    {{86.8320f, 141.1250f, -1.7934f}, {89.88206, 143.16762, 0.98801}, {86.72655, 142.95502, -1.62113}, {86.376450f, 142.209213f, -2.087786f}, {86.2837f, 142.1470f, -2.1248f}},
    {{86.8606f, 141.1250f, -1.7913f}, {89.92490, 143.08324, 0.99241}, {86.76207, 142.95502, -1.61337}, {86.411057f, 142.224243f, -2.079479f}, {86.3159f, 142.1617f, -2.1203f}},
    {{87.0364f, 141.1250f, -1.7816f}, {87.49874, 146.79129, -0.87704}, {86.59958, 142.95502, -2.01042}, {86.661430f, 141.540649f, -2.086454f}, {86.6259f, 141.4002f, -2.1287f}},
    {{86.9101f, 141.1250f, -1.7873f}, {87.81478, 146.73470, -1.50471}, {86.44321, 142.94798, -1.64015}, {86.461990f, 141.565033f, -1.743612f}, {86.3791f, 141.3978f, -1.7385f}},
    {{88.6926f, 141.1217f, 0.4424f}, {86.40992, 144.06963, 3.57221}, {88.57423, 142.94298, 0.27875}, {88.763443f, 141.965988f, -0.066454f}, {89.0450f, 141.9434f, -0.2378f}},
    {{86.8510f, 141.1250f, -1.7765f}, {87.27250, 146.79649, -0.86886}, {86.42141, 142.95502, -2.02154}, {86.485725f, 141.546982f, -2.090110f}, {86.4536f, 141.3991f, -2.1342f}},
    {{86.8461f, 141.1250f, -1.7923f}, {85.95689, 146.69901, -1.47760}, {87.12321, 142.94455, -2.18968}, {87.190636f, 141.547852f, -2.126220f}, {87.2345f, 141.3987f, -2.1564f}},
    {{86.9640f, 141.1250f, -1.7818f}, {83.02595, 143.06706, -0.49814}, {86.85676, 142.95502, -1.95497}, {87.444603f, 142.226318f, -2.064319f}, {87.5643f, 142.1442f, -2.1135f}},
    {{86.9577f, 141.1250f, -1.7834f}, {83.19257, 142.78372, -0.55989}, {86.82265, 142.95502, -1.94591}, {87.422783f, 142.252228f, -2.061382f}, {87.5419f, 142.1936f, -2.1092f}},
    {{87.2567f, 141.1250f, -1.7984f}, {83.66389, 142.54414, -1.13825}, {87.11488, 142.95502, -1.96991}, {87.737404f, 142.285507f, -2.053139f}, {87.9077f, 142.2291f, -2.0492f}},
    {{87.2923f, 141.1250f, -1.7986f}, {85.47160, 141.73044, -0.89121}, {86.92658, 142.95502, -1.80510}, {87.465408f, 142.534912f, -1.999407f}, {87.5604f, 142.5216f, -2.0773f}},
    {{87.0399f, 141.1250f, -1.7817f}, {84.70264, 141.87579, -1.08668}, {86.74428, 142.95502, -1.88123}, {87.341118f, 142.459213f, -2.012586f}, {87.4767f, 142.4501f, -2.0544f}},
    {{87.0228f, 141.1250f, -1.7807f}, {86.73839, 142.10980, 1.15923}, {86.81791, 142.95502, -1.61419}, {86.988319f, 142.399933f, -2.184806f}, {86.9412f, 142.3533f, -2.2747f}},
    {{87.3189f, 141.1250f, -2.8167f}, {87.12229, 142.70473, -1.40731}, {87.28239, 142.64276, -2.25752}, {87.300827f, 142.153336f, -3.422173f}, {87.4061f, 142.0766f, -3.5654f}},
    {{87.3365f, 141.1250f, -1.8045f}, {87.91866, 144.27925, 1.95008}, {87.12315, 142.95499, -1.84775}, {87.172852f, 142.063675f, -2.351621f}, {87.1117f, 141.9849f, -2.4151f}},
    {{86.9666f, 141.1250f, -1.7827f}, {83.49915, 143.27007, 0.42558}, {86.83624, 142.95499, -1.93546}, {87.372398f, 142.204254f, -2.149078f}, {87.4334f, 142.1291f, -2.2287f}},
    {{86.8085f, 141.1250f, -1.7888f}, {85.88616, 143.40822, 2.19011}, {86.61091, 142.95523, -1.81982}, {86.859795f, 142.197357f, -2.323452f}, {86.8236f, 142.1189f, -2.4112f}},
    {{87.1155f, 141.1250f, -1.7872f}, {87.50368, 144.54654, 1.86119}, {86.89967, 142.95503, -1.86873}, {86.974304f, 142.017853f, -2.352641f}, {86.9159f, 141.9329f, -2.4105f}},
    {{86.8132f, 141.1250f, -1.7950f}, {83.83740, 143.43655, 0.99391}, {86.66823, 142.95531, -1.93266}, {87.154694f, 142.172974f, -2.223578f}, {87.1814f, 142.1111f, -2.3120f}},
    {{86.9937f, 141.1250f, -1.7751f}, {85.34634, 141.67595, -0.88916}, {86.60063, 142.95502, -1.74826}, {87.122665f, 142.544067f, -1.960203f}, {87.2079f, 142.5517f, -2.0368f}},
    {{87.0536f, 141.1250f, -1.7829f}, {87.94376, 144.83347, 1.61333}, {86.81946, 142.95810, -1.85494}, {86.827553f, 141.976334f, -2.318691f}, {86.7628f, 141.8828f, -2.3747f}},
    {{62.2197f, 141.1250f, -0.2190f}, {64.34277, 141.90022, -1.54228}, {62.52391, 142.95412, -0.19539}, {61.975307f, 142.460144f, 0.033191f}, {61.9175f, 142.4282f, 0.1206f}},
    {{62.2206f, 141.1250f, -0.2492f}, {65.47533, 145.20401, -0.28451}, {62.05533, 142.95634, -0.03629}, {61.653095f, 141.935425f, -0.162816f}, {61.5845f, 141.8250f, -0.1040f}},
    {{62.2185f, 141.1250f, -0.3939f}, {63.10608, 141.57811, 0.95371}, {62.32800, 142.94875, 0.04233}, {62.093594f, 142.594818f, -0.422029f}, {62.0063f, 142.6026f, -0.4997f}},
    {{62.2227f, 141.1250f, -0.2563f}, {63.09592, 142.55962, 2.74169}, {62.08995, 142.89258, -0.12452}, {61.956478f, 142.289078f, -0.712092f}, {61.9167f, 142.2308f, -0.8428f}},
    {{62.2187f, 141.1250f, -0.3164f}, {64.11250, 146.38481, -0.24014}, {61.87231, 142.95407, -0.09325}, {61.687752f, 141.662872f, -0.217539f}, {61.6509f, 141.5388f, -0.1800f}},
    {{62.2187f, 141.1250f, -0.1761f}, {62.97581, 142.78348, 2.75849}, {62.09024, 142.85150, -0.08998}, {61.952667f, 142.230698f, -0.666334f}, {61.9263f, 142.1673f, -0.8069f}},
    {{62.2198f, 141.1250f, -0.2198f}, {63.01919, 141.98079, 2.35699}, {62.10839, 142.95027, 0.04317}, {61.981892f, 142.421204f, -0.563298f}, {61.9322f, 142.4001f, -0.6878f}},
    {{62.2355f, 141.1250f, -0.2461f}, {63.83636, 141.86650, -2.03932}, {62.54231, 142.95921, -0.32104}, {62.090443f, 142.467377f, 0.069528f}, {62.0386f, 142.4492f, 0.1703f}},
    {{62.2225f, 141.1250f, -0.3382f}, {64.53493, 142.24156, -2.52424}, {62.46869, 142.96088, -0.30890}, {61.965027f, 142.374008f, 0.026650f}, {61.9179f, 142.3225f, 0.1239f}},
    {{62.2319f, 141.1250f, -0.2651f}, {63.84070, 142.03946, -2.57534}, {62.50485, 142.95592, -0.32570}, {62.093967f, 142.429321f, 0.103676f}, {62.0450f, 142.3781f, 0.2355f}},
    {{62.2245f, 141.1250f, -0.2279f}, {65.10858, 143.38275, -2.63606}, {62.35276, 142.92714, -0.09426}, {61.865715f, 142.210236f, 0.176775f}, {61.8190f, 142.1063f, 0.2716f}},
    {{62.2227f, 141.1250f, -0.2451f}, {63.60413, 146.20827, -1.64759}, {62.16275, 142.94122, 0.13950}, {61.954929f, 141.660309f, 0.242836f}, {61.9198f, 141.4971f, 0.2896f}},
    {{63.5790f, 141.1250f, -1.6983f}, {67.34363, 142.80745, -0.38371}, {63.58598, 142.95502, -1.48786}, {63.019699f, 142.276382f, -1.719446f}, {62.8619f, 142.1704f, -1.8203f}},
    {{62.2184f, 141.1250f, -0.3037f}, {63.76878, 146.56659, -0.15241}, {61.82899, 142.95502, -0.09137}, {61.705879f, 141.619110f, -0.220973f}, {61.6727f, 141.4824f, -0.1888f}},
    {{62.2186f, 141.1250f, -0.3149f}, {62.81622, 142.29164, 2.74733}, {62.06757, 142.93654, -0.13788}, {61.972420f, 142.363754f, -0.751894f}, {61.9654f, 142.2947f, -0.9316f}},
    {{62.2359f, 141.1250f, -0.3947f}, {64.81837, 142.07521, 0.89899}, {62.32516, 142.95377, -0.14080}, {61.848820f, 142.401947f, -0.498479f}, {61.7482f, 142.3667f, -0.4976f}},
    {{62.2187f, 141.1250f, -0.1968f}, {63.06535, 143.80998, 2.87757}, {62.04781, 142.88116, -0.19547}, {61.932461f, 142.044495f, -0.734286f}, {61.9001f, 141.9564f, -0.8520f}},
    {{62.2183f, 141.1250f, -0.5104f}, {63.05780, 142.45416, 2.72022}, {62.07024, 142.93083, -0.35288}, {61.956360f, 142.314789f, -0.957421f}, {61.9252f, 142.2537f, -1.1089f}},
    {{62.2226f, 141.1250f, -0.2491f}, {62.87386, 145.92865, 2.20980}, {61.93924, 142.95412, -0.45264}, {61.906429f, 141.706909f, -0.751362f}, {61.9089f, 141.5572f, -0.8498f}},
    {{62.2207f, 141.1250f, -0.2361f}, {64.02671, 145.17767, -2.44003}, {62.25578, 142.92314, 0.03144}, {61.931782f, 141.870743f, 0.288362f}, {61.9087f, 141.7467f, 0.3620f}},
    {{62.2183f, 141.1250f, -0.5508f}, {63.68137, 145.12917, -2.45460}, {62.24472, 142.89424, -0.28971}, {61.954041f, 141.798233f, -0.018249f}, {61.9327f, 141.6882f, 0.0499f}},
  };
  f32 total_error = 0;
  for (const auto& s : validation) {
    const f32 error = estimate_error(s);
    assert(error < 0.053f);
    total_error += error;
  }
  assert(total_error / f32(std::size(validation)) < 0.016f);
  game::CameraPose camera{};
  camera.eye = {10, 21, 34};
  camera.at = {10, 21, 30};
  const Vec3 feet{10, 20, 30};
  std::array<f32, 12> bone{};
  bone[3] = 10; bone[7] = 21; bone[11] = 30;
  assert(estimate_hookshot_storage_point(feet, camera, bone));
  camera.at = {10, 22, 34};
  assert(!estimate_hookshot_storage_point(feet, camera, bone));
  camera.at = {10, 21, 30};
  assert(!estimate_hookshot_storage_point({0, std::numeric_limits<f32>::quiet_NaN(), 0}, camera, bone));
  bone[3] = std::numeric_limits<f32>::quiet_NaN();
  assert(!estimate_hookshot_storage_point(feet, camera, bone));
  bone[3] = 100;
  assert(!estimate_hookshot_storage_point(feet, camera, bone));
  bone[3] = 10;
  camera.eye[0] = std::numeric_limits<f64>::infinity();
  assert(!estimate_hookshot_storage_point(feet, camera, bone));
}

void test_two_bone_estimate() {
  // All 21 complete, independently held-out captures in log2(1).txt.
  struct Sample {Vec3 feet; std::array<f64,3> eye,at; Vec3 left,right,stored;};
  constexpr Sample data[] = {
    {{1.410700f, 105.067300f, 14.922000f}, {1.661830, 108.000760, 11.039000}, {1.609840, 106.897280, 14.987370}, {1.449771f, 106.030121f, 15.486135f}, {1.096976f, 105.758865f, 15.080812f}, {1.498900f, 105.941500f, 15.562400f}},
    {{0.612600f, 105.003100f, 15.021600f}, {0.333090, 106.832720, 10.876580}, {0.805490, 106.833050, 14.948880}, {0.716595f, 106.132851f, 15.523884f}, {0.324253f, 105.763832f, 15.251225f}, {0.775200f, 106.061000f, 15.602300f}},
    {{0.476200f, 104.997200f, 15.053100f}, {0.925420, 110.030000, 12.850800}, {0.639030, 106.827190, 15.394410}, {0.478990f, 105.600830f, 15.613651f}, {0.165744f, 105.625618f, 15.095330f}, {0.513000f, 105.493600f, 15.662400f}},
    {{-0.009400f, 105.063000f, 15.142100f}, {0.676930, 105.624360, 13.368290}, {0.270480, 106.892940, 14.873050}, {-0.004762f, 106.477058f, 15.357139f}, {-0.353369f, 105.987495f, 15.238040f}, {0.002000f, 106.467500f, 15.459900f}},
    {{0.328000f, 104.991300f, 15.070700f}, {0.278810, 105.867280, 12.339640}, {0.509030, 106.821410, 14.853700}, {0.412599f, 106.352074f, 15.442028f}, {0.038634f, 105.890846f, 15.301208f}, {0.460000f, 106.319700f, 15.531700f}},
    {{0.291600f, 104.990000f, 15.095500f}, {0.979600, 105.766220, 12.690160}, {0.533140, 106.820020, 14.909190}, {0.258944f, 106.372047f, 15.443810f}, {-0.053639f, 105.927414f, 15.233647f}, {0.288800f, 106.331400f, 15.544000f}},
    {{1.537100f, 105.073400f, 14.895900f}, {-1.929780, 107.147820, 12.663990}, {1.615330, 106.903940, 14.709170}, {2.022513f, 106.089760f, 15.114492f}, {1.550612f, 105.739014f, 15.260178f}, {2.117600f, 106.026700f, 15.123900f}},
    {{2.311800f, 105.069800f, 14.641400f}, {1.974530, 110.218480, 12.591980}, {2.592420, 106.899810, 14.918920}, {2.510512f, 105.645126f, 15.155407f}, {2.026675f, 105.691238f, 14.786611f}, {2.557400f, 105.517500f, 15.187600f}},
    {{1.619200f, 105.074300f, 14.866300f}, {1.258970, 105.676860, 12.872790}, {1.727240, 106.904290, 14.515380}, {1.703546f, 106.365883f, 15.060245f}, {1.356156f, 105.900528f, 15.101124f}, {1.791900f, 106.410200f, 15.167100f}},
    {{1.173300f, 105.055500f, 14.967600f}, {0.846920, 110.141710, 12.821440}, {1.446790, 106.885480, 15.239510}, {1.367085f, 105.577972f, 15.491566f}, {0.890736f, 105.609367f, 15.115885f}, {1.411400f, 105.473000f, 15.527300f}},
    {{0.918300f, 105.032600f, 15.005000f}, {1.516860, 105.878150, 12.408370}, {1.147430, 106.862530, 14.829420}, {0.896424f, 106.290146f, 15.376057f}, {0.581480f, 105.856735f, 15.160218f}, {0.929300f, 106.260100f, 15.476400f}},
    {{1.089600f, 105.048400f, 14.981200f}, {0.766690, 106.219010, 11.714170}, {1.265120, 106.879010, 14.813800}, {1.200706f, 106.246147f, 15.413663f}, {0.812995f, 105.822777f, 15.228671f}, {1.258000f, 106.195400f, 15.497300f}},
    {{0.630900f, 105.004700f, 15.018600f}, {1.918330, 109.222910, 12.153380}, {0.746500, 106.838360, 15.276000}, {0.475089f, 105.753014f, 15.587702f}, {0.298026f, 105.639923f, 15.013596f}, {0.487300f, 105.654500f, 15.662400f}},
    {{0.859300f, 105.026800f, 15.006100f}, {2.765980, 106.009680, 12.755010}, {1.122790, 106.856770, 14.985610}, {0.659459f, 106.286842f, 15.365822f}, {0.482753f, 105.838303f, 14.985646f}, {0.627500f, 106.235200f, 15.470000f}},
    {{1.522400f, 105.072700f, 14.898800f}, {1.222250, 105.845430, 12.423700}, {1.672170, 106.902730, 14.632010}, {1.633517f, 106.397583f, 15.211853f}, {1.256652f, 105.926064f, 15.158636f}, {1.698600f, 106.353000f, 15.295200f}},
    {{2.045200f, 105.077100f, 14.735400f}, {-0.129420, 105.920300, 13.204640}, {1.968380, 106.907070, 14.456600}, {2.389555f, 106.333809f, 14.872377f}, {2.064255f, 105.867134f, 15.102900f}, {2.493900f, 106.296200f, 14.895500f}},
    {{0.399600f, 110.758900f, 23.501100f}, {3.697590, 112.196140, 21.873680}, {0.580720, 112.588870, 23.628640}, {0.007564f, 111.890213f, 23.796595f}, {0.070627f, 111.487091f, 23.329475f}, {-0.073100f, 111.820400f, 23.875200f}},
    {{-0.194600f, 110.726700f, 23.415000f}, {2.462790, 112.267040, 20.680570}, {0.010030, 112.556740, 23.484870}, {-0.472654f, 111.875076f, 23.827484f}, {-0.555447f, 111.482582f, 23.363514f}, {-0.513800f, 111.807800f, 23.927900f}},
    {{-0.499500f, 110.742100f, 23.413200f}, {1.066630, 111.372330, 22.003380}, {-0.153610, 112.572600, 23.331930}, {-0.631989f, 112.101219f, 23.661268f}, {-0.857770f, 111.615967f, 23.351103f}, {-0.684600f, 112.094800f, 23.756800f}},
    {{-0.613000f, 110.734000f, 23.293300f}, {2.186750, 112.450260, 20.399190}, {-0.421770, 112.563980, 23.378460}, {-0.899641f, 111.831223f, 23.739273f}, {-0.974904f, 111.460327f, 23.245924f}, {-0.954700f, 111.773900f, 23.834300f}},
    {{15.803700f, 110.036500f, 12.026400f}, {14.570240, 111.277760, 8.864000}, {15.933720, 111.866520, 11.830350}, {16.065872f, 111.255791f, 12.423068f}, {15.609272f, 110.839340f, 12.341106f}, {16.134700f, 111.200600f, 12.518500f}},
  };
  f32 old_sum=0,new_sum=0,new_max=0;
  for (const auto& t:data) {
    game::CameraPose c{}; c.eye=t.eye; c.at=t.at;
    std::array<f32,12> l{},r{};
    l[3]=t.left.x;l[7]=t.left.y;l[11]=t.left.z;
    r[3]=t.right.x;r[7]=t.right.y;r[11]=t.right.z;
    const auto old=estimate_hookshot_storage_point(t.feet,c,l);
    const auto improved=estimate_hookshot_storage_point(t.feet,c,l,&r);
    assert(old && improved && dist(*old,*improved)<=0.0401f);
    old_sum+=dist(*old,t.stored);
    const auto e=dist(*improved,t.stored);new_sum+=e;new_max=std::max(new_max,e);
    r[3]=std::numeric_limits<f32>::quiet_NaN();
    const auto fallback=estimate_hookshot_storage_point(t.feet,c,l,&r);
    assert(fallback && dist(*fallback,*old)<1e-6f);
  }
  assert(old_sum/f32(std::size(data))>0.020f);
  assert(new_sum/f32(std::size(data))<0.013f);
  assert(new_max<0.027f);
  // The original steep-up calculation is not overridden by the correction.
  game::CameraPose c{};c.eye={0,0,0};c.at={0,10,1};
  std::array<f32,12> l{},r{};l[7]=1.2f;r[7]=0.9f;r[3]=0.3f;
  const auto a=estimate_hookshot_storage_point({},c,l);
  const auto b=estimate_hookshot_storage_point({},c,l,&r);
  assert(a && b && dist(*a,*b)<1e-6f);
  std::printf("hss two-bone estimate: %zu held-out samples, old %.3f cm, new %.3f cm, max %.3f cm\n",
      std::size(data),double(old_sum*100/std::size(data)),double(new_sum*100/std::size(data)),double(new_max*100));
}

void test_refined_release_pose() {
  // All 29 complete newest-log setups, excluded from model fitting.
  struct Sample {Vec3 feet; std::array<f64,3> eye,at; Vec3 left,right,stored;};
  constexpr Sample data[] = {
    {{0.419300f, 104.995100f, 15.047800f}, {0.341560, 105.897700, 12.260380}, {0.599190, 106.825080, 14.836520}, {0.519231f, 106.297585f, 15.421327f}, {0.146216f, 105.841469f, 15.284130f}, {0.570500f, 106.262000f, 15.511100f}}, // f5308
    {{0.471000f, 104.996300f, 15.040900f}, {0.109700, 106.302480, 11.567240}, {0.650220, 106.826320, 14.896570}, {0.596413f, 106.204132f, 15.493055f}, {0.201207f, 105.791801f, 15.292532f}, {0.656400f, 106.152100f, 15.569300f}}, // f5534
    {{0.270200f, 104.988600f, 15.081900f}, {0.670560, 105.844100, 12.425070}, {0.485050, 106.818580, 14.892210}, {0.311194f, 106.312538f, 15.458183f}, {-0.033812f, 105.852654f, 15.265347f}, {0.348400f, 106.275700f, 15.550600f}}, // f5746
    {{0.276100f, 104.985000f, 14.948300f}, {0.355580, 105.502050, 13.179430}, {0.450900, 106.814990, 14.573350}, {0.373355f, 106.437111f, 15.105364f}, {-0.007326f, 105.941887f, 15.135142f}, {0.402000f, 106.432800f, 15.217500f}}, // f6390
    {{0.302500f, 104.989900f, 15.070500f}, {0.366370, 105.267090, 13.833490}, {0.443300, 106.819940, 14.526190}, {0.441990f, 106.509979f, 15.051358f}, {0.028112f, 105.991776f, 15.224873f}, {0.414300f, 106.574200f, 15.168900f}}, // f7207
    {{0.183400f, 104.983700f, 15.059000f}, {0.254390, 105.394430, 13.562650}, {0.344910, 106.813710, 14.606450}, {0.263397f, 106.519684f, 15.109568f}, {-0.112846f, 106.033028f, 15.226934f}, {0.291700f, 106.539000f, 15.210200f}}, // f7424
    {{1.288800f, 105.061300f, 14.946200f}, {0.922140, 105.500960, 13.424990}, {1.327070, 106.891290, 14.485670}, {1.373221f, 106.479897f, 14.989712f}, {1.048066f, 105.992081f, 15.193592f}, {1.436600f, 106.486400f, 15.077400f}}, // f7613
    {{1.327100f, 105.063400f, 14.941800f}, {0.907750, 105.493310, 13.458400}, {1.343730, 106.893440, 14.473770}, {1.414657f, 106.463829f, 14.979856f}, {1.101238f, 105.979767f, 15.200284f}, {1.476100f, 106.483700f, 15.057400f}}, // f8046
    {{1.971900f, 105.077500f, 14.765100f}, {1.408710, 105.438240, 13.489820}, {1.891350, 106.907480, 14.260010}, {2.042115f, 106.507172f, 14.728340f}, {1.781030f, 106.019272f, 15.034176f}, {2.101600f, 106.542200f, 14.790200f}}, // f8394
    {{2.022600f, 105.078700f, 14.756500f}, {1.268410, 105.535580, 13.337190}, {1.953390, 106.908680, 14.310640}, {2.125946f, 106.489296f, 14.795916f}, {1.860464f, 106.002136f, 15.058870f}, {2.209500f, 106.488800f, 14.854900f}}, // f8578
    {{1.419700f, 105.068200f, 14.925600f}, {-0.315380, 106.944630, 11.155870}, {1.576270, 106.898150, 14.793110}, {1.698840f, 106.124535f, 15.359598f}, {1.237193f, 105.758286f, 15.243542f}, {1.777100f, 106.065700f, 15.408600f}}, // f9085
    {{0.496600f, 104.998000f, 15.055900f}, {1.602860, 107.364620, 11.143960}, {0.690500, 106.827960, 15.104970}, {0.422001f, 106.077904f, 15.595148f}, {0.155269f, 105.755783f, 15.162013f}, {0.450400f, 106.003700f, 15.683900f}}, // f9385
    {{0.691200f, 105.010700f, 15.017900f}, {2.494200, 108.143030, 12.075780}, {0.809790, 106.808740, 15.185730}, {0.457831f, 105.925316f, 15.549209f}, {0.340751f, 105.692268f, 14.999577f}, {0.457800f, 105.825500f, 15.637800f}}, // f10223
    {{1.226200f, 105.059300f, 14.971800f}, {1.806720, 107.460650, 10.956460}, {1.424620, 106.889320, 14.998440}, {1.221368f, 106.097229f, 15.515121f}, {0.897706f, 105.773529f, 15.120427f}, {1.261700f, 106.013500f, 15.601600f}}, // f10406
    {{1.347500f, 105.064700f, 14.940800f}, {0.266860, 105.786320, 12.839210}, {1.383880, 106.894660, 14.622200}, {1.554219f, 106.344742f, 15.181467f}, {1.191926f, 105.872375f, 15.278696f}, {1.640600f, 106.319200f, 15.233100f}}, // f10853
    {{1.592400f, 105.073900f, 14.872800f}, {-1.813550, 108.286810, 13.250240}, {1.754080, 106.903890, 14.723170}, {2.156420f, 105.939049f, 15.040333f}, {1.617548f, 105.703636f, 15.219793f}, {2.243400f, 105.849500f, 15.039800f}}, // f11787
    {{1.044300f, 105.044500f, 14.993500f}, {-0.633110, 107.133480, 11.229900}, {1.212090, 106.874500, 14.882040}, {1.321645f, 106.093826f, 15.442514f}, {0.848836f, 105.743645f, 15.303860f}, {1.402800f, 106.017200f, 15.495800f}}, // f12021
    {{0.326900f, 104.991100f, 15.068500f}, {0.123120, 110.673850, 14.122580}, {0.695380, 106.821110, 15.402770}, {0.604698f, 105.418739f, 15.461355f}, {0.070934f, 105.576889f, 15.221832f}, {0.644400f, 105.297600f, 15.496200f}}, // f12357
    {{0.130600f, 104.988300f, 15.120400f}, {0.450380, 110.666730, 14.193600}, {0.271580, 106.818310, 15.596350}, {0.170104f, 105.455383f, 15.599808f}, {-0.182216f, 105.626976f, 15.117952f}, {0.174000f, 105.303700f, 15.652200f}}, // f12539
    {{1.687400f, 105.077600f, 14.868600f}, {0.941340, 105.475550, 13.602340}, {1.567700, 106.908130, 14.393800}, {1.762710f, 106.490440f, 14.853446f}, {1.530681f, 106.010635f, 15.167978f}, {1.841300f, 106.510900f, 14.911600f}}, // f12963
    {{1.361200f, 105.064800f, 14.931800f}, {1.092620, 105.338800, 13.728550}, {1.349810, 106.894840, 14.367700}, {1.458521f, 106.519608f, 14.884541f}, {1.123712f, 106.003853f, 15.165792f}, {1.472600f, 106.576300f, 14.988500f}}, // f13255
    {{1.298300f, 105.059400f, 14.917200f}, {1.085410, 105.470180, 13.434410}, {1.371450, 106.889460, 14.442320}, {1.381945f, 106.500984f, 14.946804f}, {1.038955f, 106.015053f, 15.137417f}, {1.430700f, 106.518900f, 15.039300f}}, // f13795
    {{1.310900f, 105.062100f, 14.939200f}, {1.096640, 105.487540, 13.423050}, {1.389240, 106.892120, 14.474580}, {1.394888f, 106.488655f, 14.977461f}, {1.055100f, 105.998726f, 15.159479f}, {1.442500f, 106.504000f, 15.070500f}}, // f14296
    {{1.330500f, 105.063300f, 14.938300f}, {1.113480, 105.459590, 13.487960}, {1.396630, 106.893360, 14.453260}, {1.412166f, 106.488617f, 14.949854f}, {1.074667f, 106.007225f, 15.155128f}, {1.456700f, 106.515300f, 15.039400f}}, // f14588
    {{0.922800f, 105.032900f, 15.002600f}, {0.912210, 105.428710, 13.537030}, {1.056500, 106.862900, 14.531400}, {1.000234f, 106.479401f, 15.026014f}, {0.636623f, 105.992432f, 15.180240f}, {1.033700f, 106.502900f, 15.122500f}}, // f14956
    {{0.759200f, 105.016700f, 15.003500f}, {0.838630, 105.484090, 13.371330}, {0.929300, 106.846720, 14.592700}, {0.833046f, 106.458504f, 15.107243f}, {0.463499f, 105.964546f, 15.181672f}, {0.867000f, 106.462600f, 15.206000f}}, // f15416
    {{0.192000f, 104.986100f, 15.103500f}, {0.590580, 105.592610, 13.106460}, {0.420690, 106.816590, 14.818380}, {0.238729f, 106.389923f, 15.359266f}, {-0.123462f, 105.903862f, 15.265090f}, {0.262100f, 106.378600f, 15.461200f}}, // f15635
    {{-1.042600f, 105.043100f, 14.582600f}, {-1.766040, 106.870000, 10.494720}, {-0.858750, 106.873140, 14.489220}, {-0.885388f, 106.247993f, 15.070406f}, {-1.300727f, 105.888611f, 14.838048f}, {-0.819800f, 106.180800f, 15.143400f}}, // f16593
    {{-0.826700f, 105.038500f, 14.560300f}, {-1.897470, 107.246020, 10.603330}, {-0.640080, 106.868550, 14.487460}, {-0.592201f, 106.004410f, 15.050872f}, {-1.050390f, 105.663963f, 14.830011f}, {-0.532400f, 105.937800f, 15.130400f}}, // f16752
  };
  f32 old_sum=0,new_sum=0,old_max=0,new_max=0;
  for (const auto& t:data) {
    game::CameraPose c{}; c.eye=t.eye; c.at=t.at;
    std::array<f32,12> l{},r{};
    l[3]=t.left.x;l[7]=t.left.y;l[11]=t.left.z;
    r[3]=t.right.x;r[7]=t.right.y;r[11]=t.right.z;
    const auto old=estimate_hookshot_storage_point(t.feet,c,l,&r);
    const auto refined=estimate_hookshot_storage_point(t.feet,c,l,&r,true);
    assert(old && refined && dist(*old,*refined)<0.0701f);
    const auto e0=dist(*old,t.stored), e1=dist(*refined,t.stored);
    old_sum+=e0;new_sum+=e1;old_max=std::max(old_max,e0);new_max=std::max(new_max,e1);
    r[3]=std::numeric_limits<f32>::quiet_NaN();
    const auto fallback=estimate_hookshot_storage_point(t.feet,c,l,&r,true);
    const auto plain=estimate_hookshot_storage_point(t.feet,c,l);
    assert(fallback && plain && dist(*fallback,*plain)<1e-6f);
  }
  assert(new_sum/f32(std::size(data))<0.0130f);
  assert(new_sum<old_sum*0.7f);
  assert(new_max<0.040f);
  // Out-of-range feature and NaN are no-op, not extrapolation.
  assert(game::hss_release_pose_refinement({0,1,0,0,2,0,0,0}).len_sq()==0);
  assert(game::hss_release_pose_refinement({0,1,0,0,1,0,0,
      std::numeric_limits<f32>::quiet_NaN()}).len_sq()==0);
  std::printf("hss refined release pose: %zu held-out, mean %.3f -> %.3f cm, max %.3f -> %.3f cm\n",
      std::size(data),double(old_sum*100/std::size(data)),double(new_sum*100/std::size(data)),
      double(old_max*100),double(new_max*100));
}

void test_aiming_and_body() {
  LinkState s{.hand=5,.zr=5,.action=40,.weapon=6};
  using platform::btn::ZR;
  assert(!hookshot_aiming(s,0)); // held in hand, not aiming
  assert(hookshot_aiming(s,ZR));
  assert(!hookshot_aiming(s,ZR|B)); // cancel
  s.zr=0; assert(!hookshot_aiming(s,ZR)); s.zr=5;
  s.action=65; assert(hookshot_aiming(s,ZR));
  s.action=1; assert(!hookshot_aiming(s,ZR)); s.action=40;
  s.hand=1; assert(!hookshot_aiming(s,ZR));
  assert(features::hss_fresh_aim_release(103,100,1,1));
  assert(!features::hss_fresh_aim_release(105,100,1,1));
  assert(!features::hss_fresh_aim_release(103,100,1,2));
  auto cap=hookshot_stationary_capsule({1,2,3},{0.075f,0.2f});
  assert(cap && cap->radius==0.075f && dist_sq(cap->b,{1,2,3.2f})<1e-10f);
  assert(!hookshot_stationary_capsule({1,2,3},{0,0.2f}));
  HookshotBulletPose pose{.pos={1,2,3},.rot={0,0,1,0,1,0,-1,0,0}};
  cap=hookshot_pose_capsule(pose,{0.075f,0.2f},true);
  assert(cap && cap->stored && dist_sq(cap->a,{1,2,3})==0 && dist_sq(cap->b,{1.2f,2,3})<1e-10f);
  pose.rot={1,0,0,0,0,1,0,-1,0}; // vertical capsule
  cap=hookshot_pose_capsule(pose,{0.075f,0.2f});
  assert(cap && dist_sq(cap->b,{1,2.2f,3})<1e-10f);
  pose.rot[0]=0; assert(!hookshot_pose_capsule(pose,{0.075f,0.2f}));
  setup(); HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w=weapon(1);
  mem.writes=0;
  assert(!read_hookshot_body(active_env(),w.key)); // no validated live shape in basic fixture
  assert(mem.writes==0);
  // Install a verified wrapper, pure getter handle and native capsule.
  const uptr wrapper=mem.base+0x4000, handle=mem.base+0x4100,
      data=mem.base+0x4200, handle_vt=mem.base+0x4300;
  put(w.bullet+0xe8,wrapper);
  put(wrapper,mem.base+0x4bcbd60u);
  put(wrapper+0xe0,handle);
  put(handle,handle_vt);
  put(handle_vt+0x10,mem.base+0x5836e0u);
  put(handle+8,data);
  put(data,mem.base+0x482f5d0u);
  put<u32>(data+8,0xb0);
  put<i32>(data+0x38,0x40);
  put<u32>(data+0x3c,2);
  put(data+0x68,0.075f);
  put(data+0x78,Vec3{0,0,0.20f});
  put(data+0x84,Vec3{});
  // Body is hidden when idle, then drawn at the current flight pose.
  put(w.bullet+0x4c,HookshotBulletPose{.pos=kFeet,.rot={0,0,1,0,1,0,-1,0,0}});
  mem.writes=0;
  assert(!read_hookshot_body(active_env(),w.key) && mem.writes==0);
  put<u8>(w.rec+kRecActive,1); enable(w.bullet); mem.writes=0;
  cap=read_hookshot_body(active_env(),w.key);
  assert(cap && !cap->stored && dist_sq(cap->b,kFeet+Vec3{0.2f,0,0})<1e-10f && mem.writes==0);
  put<u8>(w.rec+kRecActive,0);
  arm_live(w,kFeet); mem.writes=0;
  cap=read_hookshot_body(active_env(),w.key);
  assert(cap && cap->stored && dist_sq(cap->a,kFeet)==0 && mem.writes==0);
  mem.fail_read=data; assert(!read_hookshot_body(active_env(),w.key)); mem.fail_read=0;
  assert(mem.writes==0);
  const auto* toggle=action(f,"show hookshot hitbox","scene interaction");
  assert(toggle && !toggle->read()); toggle->write(true); assert(f.show_hookshot_hitbox);

  // Capture actual geometry before the scene is replaced. Use a mock camera
  // with the old point visible and a Link position far beyond the old 40m limit.
  const Vec3 retained_pos{0.1f,0.2f,0.3f};
  const uptr display=mem.base+0x4600, display_holder=mem.base+0x4500;
  build.disp_ptr.value=0x120;
  put(mem.base+0x120,display_holder); put(display_holder,display);
  put(display+0x29c,Vec3{100,100,100});
  arm_live(w,retained_pos);
  put(w.bullet + 0x4C, HookshotBulletPose{.pos = retained_pos, .rot = {1,0,0,0,1,0,0,0,1}});
  mem.writes=0;
  f.on_frame(false);
  assert(f.have()==1 && mem.writes==0);
  static render::UiFrame ui;
  static render::Overlay3DList list;
  list.clear();
  render::Overlay3D overlay(list);
  overlay.set_camera(Mat44{});
  f.on_overlay(overlay);
  assert(list.lines.size()>0);
  const auto live_line=list.lines[0];
  assert(live_line.rgba==0xFF50E080u && live_line.hookshot_capsule());

  // The held capsule retains its normal opacity through the item-wheel fade.
  static render::Overlay3DList paused;
  paused.copy_active_from(list);
  auto marker = live_line;
  marker.rank = static_cast<u8>(render::OverlaySource::Other);
  assert(paused.lines.push_back(marker));
  paused.fade = 0.25f;
  paused.keep_hookshot_capsule = true;
  assert(paused.line_fade(live_line) == 1.0f && paused.line_fade(marker) == 0.25f);

  const Vec3 delta{0.30f, 0.0f, 0.0f};
  assert(f.set_storage_at(retained_pos + delta, w.key));
  mem.writes = 0;
  f.refresh_paused_capsule(paused);
  assert(mem.writes == 0 && paused.lines.size() == list.lines.size() + 1);
  assert(!paused.lines[0].hookshot_capsule() && dist_sq(paused.lines[0].a, marker.a) == 0);
  const auto moved_line = paused.lines[1];
  assert(moved_line.hookshot_capsule() && paused.line_fade(moved_line) == 1.0f);
  assert(dist_sq(moved_line.a, live_line.a + delta) < 1e-10f);
  assert(dist_sq(moved_line.b, live_line.b + delta) < 1e-10f);

  paused.fade = 0;
  paused.retain_hookshot_capsule();
  assert(paused.has_camera && paused.lines.size() == list.lines.size());
  assert(paused.line_fade(paused.lines[0]) == 1.0f);
  assert(f.set_storage_at(retained_pos, w.key));
  f.refresh_paused_capsule(paused);
  assert(paused.lines.size() == list.lines.size() && paused.line_fade(paused.lines[0]) == 1.0f);
  assert(dist_sq(paused.lines[0].a, live_line.a) == 0);
  paused.keep_hookshot_capsule = false;
  assert(paused.line_fade(paused.lines[0]) == 0.0f);

  f.on_frame(false);
  // Scene changes and transient controller disable do not erase the copy.
  put(scene_slot,mem.base+0x1500);
  disable(w.bullet);
  mem.writes=0;
  f.on_frame(false); f.on_ui_frame(ui);
  assert(f.have()==0 && ui.hss.carried && ui.hss.stored && ui.hss.uncertain);
  assert(ui.hss.label()=="Have HSS: carried" && !ui.hss.contact && !ui.hss.hookable);
  assert(std::string_view(ui.hss.coords.data())=="X: 0.10   Y: 0.20   Z: 0.30");
  list.clear(); render::Overlay3D carried_overlay(list); carried_overlay.set_camera(Mat44{});
  f.on_overlay(carried_overlay);
  assert(list.lines.size()>0 && list.lines[0].rgba==0xFFFFB84Du);
  assert(dist_sq(list.lines[0].a,live_line.a)==0 && dist_sq(list.lines[0].b,live_line.b)==0);
  assert(mem.writes==0);

  // A genuine live observation can turn the display green again, but
  // equipping (ready) without firing must not discard the cross-area copy.
  arm_live(w,retained_pos);
  f.on_frame(false); f.on_ui_frame(ui);
  assert(f.have()==1 && !ui.hss.carried && ui.hss.stored);
  put<u8>(w.rec+kRecReady,1);
  f.on_frame(false); f.on_ui_frame(ui);
  assert(f.have()==1 && ui.hss.stored && !ui.hss.carried);
  // Live contact is read anew after the ready flip; the validated capsule
  // turns green, and returning to the original scene keeps it confirmed.
  const uptr contacts=get<uptr>(w.bullet+0xf0);
  put<u32>(contacts+0xa0,1);
  put<u32>(contacts+8,0);
  f.on_frame(false); f.on_ui_frame(ui);
  assert(ui.hss.contact==false && ui.hss.contact_label()=="Contact: no");
  put(scene_slot,mem.base+0x1400);
  f.on_frame(false); f.on_ui_frame(ui);
  assert(f.have()==1 && !ui.hss.carried && ui.hss.contact==false);
  list.clear(); render::Overlay3D confirmed_overlay(list); confirmed_overlay.set_camera(Mat44{});
  f.on_overlay(confirmed_overlay);
  assert(list.lines.size()>0 && list.lines[0].rgba==0xFF50E080u);
  assert(dist_sq(list.lines[0].a,live_line.a)==0);
  // The next actual shot clears the cache without any forced setup hit.
  action(f,kHit)->write(true);
  put<u8>(w.rec+kRecActive,1);
  disable(w.bullet);
  mem.writes=0;
  f.on_frame(false); f.on_ui_frame(ui);
  assert(!ui.hss.carried && !ui.hss.stored && mem.writes==0);
  list.clear(); render::Overlay3D after(list); after.set_camera(Mat44{});
  f.on_overlay(after);
  assert(list.lines.size()==0 && mem.writes==0);
  std::puts("test_hsstore: cross-area HUD and exact capsule retained; equip, reconfirmation and consumption");
}

void test_native_capsule_decode() {
  std::array<u8, 0xb0> bytes{};
  store_le<u32>(bytes.data()+8, 0xb0u);
  store_le<i32>(bytes.data()+0x38, 0x40);
  store_le<u32>(bytes.data()+0x3c, 2u);
  store_le<Vec3>(bytes.data()+0x78, Vec3{0,0,0.21f});
  store_le<Vec3>(bytes.data()+0x84, Vec3{0,0,0});
  store_le<f32>(bytes.data()+0x68, 0.08f);
  const auto cap = decode_hss_native_capsule(bytes);
  assert(cap && cap->aligned_geometry());
  const auto g = *cap->aligned_geometry();
  assert(g.radius == 0.08f && g.length == 0.21f);
  const auto body = hookshot_stationary_capsule({1,2,3},g);
  assert(body && body->radius == g.radius && dist_sq(body->b,{1,2,3.21f})<1e-10f);
  assert(hss_capsule_support({0,0,-1},g) == g.radius + g.length);
  store_le<Vec3>(bytes.data()+0x78, Vec3{0.21f,0,0});
  assert(decode_hss_native_capsule(bytes) && !decode_hss_native_capsule(bytes)->aligned_geometry());
  store_le<f32>(bytes.data()+0x68, std::numeric_limits<f32>::quiet_NaN());
  assert(!decode_hss_native_capsule(bytes));
  store_le<f32>(bytes.data()+0x68, 0.08f);
  store_le<i32>(bytes.data()+0x38, -4);
  assert(!decode_hss_native_capsule(bytes));
  store_le<i32>(bytes.data()+0x38, 0x70);
  assert(!decode_hss_native_capsule(bytes));
  store_le<i32>(bytes.data()+0x38, 0x40);
  store_le<u32>(bytes.data()+0x3c, 3u);
  assert(!decode_hss_native_capsule(bytes));
  assert(!decode_hss_native_capsule(std::span<const u8>(bytes).first(0x70)));
}

void test_native_initialization() {
  using P=HookshotRecordPresence;
  using features::hss_native_wait_label;
  setup();
  const auto& env=active_env();
  const auto w=weapon(1);
  const uptr ai=mem.base+0x2B00;
  assert(hookshot_record_presence(env,kHookshotKey)==P::Present);
  assert(hookshot_record_presence(env,kLongshotKey)==P::Present);
  // A cold game may have an empty table, a zero-count bucket, or no AI yet.
  put<u32>(ai+0x2C,0); mem.writes=0;
  assert(hookshot_record_presence(env,kHookshotKey)==P::Absent);
  assert(hookshot_record_presence(env,kLongshotKey)==P::Absent);
  assert(!hookshot_weapon_record(env,kHookshotKey) && mem.writes==0);
  // Regression: both weapon records exist at startup even with only
  // the basic Hookshot owned. An allocated Longshot is not ownership.
  using W=features::HssAimWeapon;
  using features::hss_aim_weapon;
  assert(hss_aim_weapon(1,0,P::Present)==W::Hookshot);
  assert(hss_aim_weapon(1,-1,P::Present)==W::Hookshot);
  assert(hss_aim_weapon(1,1,P::Present)==W::Longshot);
  assert(hss_aim_weapon(1,1,P::Absent)==W::Longshot);
  assert(hss_aim_weapon(-1,0,P::Present)==W::Hookshot);
  assert(hss_aim_weapon(-1,-1,P::Present)==W::Unknown);
  assert(hss_aim_weapon(-1,-1,P::Absent)==W::Hookshot);
  assert(hss_aim_weapon(-1,-1,P::Unknown)==W::Unknown);
  assert(hss_native_wait_label(true,false)=="fire hookshot once to initialize");
  assert(hss_native_wait_label(true,true).empty());
  assert(hss_native_wait_label(false,false)=="native unavailable");
  assert(hss_native_wait_label(false,true)=="native unavailable");
  // Mapped table but unreadable count is not provable absence.
  mem.fail_read=ai+0x2C;
  assert(hookshot_record_presence(env,kHookshotKey)==P::Unknown);
  mem.fail_read=0;
  put<u32>(ai+0x2C,2);
  put<u32>(buckets+0x38+8,0); mem.writes=0;
  assert(hookshot_record_presence(env,kHookshotKey)==P::Absent && mem.writes==0);
  mem.fail_read=buckets; // failure on *another* row must not imply absence
  assert(hookshot_record_presence(env,kHookshotKey)==P::Unknown);
  mem.fail_read=0;
  put<u32>(buckets+0x38+8,1);
  put<uptr>(buckets+0x38+0x10,0);
  assert(hookshot_record_presence(env,kHookshotKey)==P::Unknown);
  put(buckets+0x38+0x10,w.rec);
  // Idle record with a NaN in uninitialized shot coordinates still exposes
  // a verified record/shape identity. Active corrupt snapshots fail closed.
  put(w.rec+kRecStart,Vec3{std::numeric_limits<f32>::quiet_NaN(),0,0});
  mem.writes=0;
  auto r=read_hookshot_aim(env,kHookshotKey);
  assert(r && !r->record_pose_valid && r->rec==w.rec && !r->active && mem.writes==0);
  put<u8>(w.rec+kRecActive,1); mem.writes=0;
  assert(!read_hookshot_aim(env,kHookshotKey) && mem.writes==0);
  put<u8>(w.rec+kRecActive,0);
  // No record plus no aim is now an actionable idle label, not "no record".
  put<u32>(ai+0x2C,0);
  HsStoreFeature f; f.show_predictor=true; f.show_status=false;
  f.on_frame(false);
  static render::UiFrame ui; f.on_ui_frame(ui);
  assert(ui.hss.aim=="aim hookshot");
  assert(f.have()<0); // no fake HSS state was written
  std::puts("test_hsstore: cold record detection, native initialization policy, native binding gate and idle labels passed");
}

// Exercise the HUD itself using real mock GameData stock fields and live
// records for both weapons, matching the user's startup log.
void test_aim_weapon_ownership() {
  setup();
  const uptr comps=mem.base+0x2600, player=mem.base+0x3600, actions=mem.base+0x4b00;
  const uptr main_action=mem.base+0x4d10, weapon_action=mem.base+0x4e00;
  put(comps+off::kCompPlayer,player);
  put(player+0x18,link);
  put<i32>(player+off::kPlayerHeldKind,5);
  put<i32>(player+off::kPlayerZrItem,5);
  put<i32>(player+off::kPlayerOnGround,1);
  put(comps+off::kCompActions,actions);
  put(actions+off::kActionMainSlot,main_action);
  put(actions+off::kActionWeaponSlot,weapon_action);
  put<i32>(main_action+off::kActionId,40);
  put<i32>(weapon_action+off::kActionId,6);
  assert(hookshot_aiming(read_link_state(),platform::btn::ZR));

  const uptr mgr=mem.base+0x1600, objects=mem.base+0x1800, table=mem.base+0x1900;
  build.gd_mgr_ptr.value=0x110;
  build.gd_getint={}; // Use bounded direct GameData reads on desktop.
  put(mem.base+0x110,mem.base+0x118);
  put(mem.base+0x118,mgr);
  put(mgr+kGdIntType,GdTypeEntry{0,2,0,objects,table,0,8});
  const std::array keys{murmur3("PouchData.Item_Hookshot.StockNum"),
                        murmur3("PouchData.Item_Longshot.StockNum")};
  for (u32 i=0;i<keys.size();++i) {
    put(objects+0x28*i,mem.base+build.vt_int_field);
    u32 slot=keys[i]%8;
    while (get<u32>(table+8*slot)) slot=(slot+1)%8;
    put(table+8*slot,std::array<u32,2>{keys[i],i});
  }
  put<i32>(objects+0x1c,1);
  put<i32>(objects+0x28+0x1c,0);
  assert(hookshot_record_presence(active_env(),kLongshotKey)==HookshotRecordPresence::Present);
  HsStoreFeature f; f.show_predictor=true;
  static render::UiFrame ui;
  auto& input=platform::npad_input().arbitrator();
  input={};
  auto check=[&](std::string_view label) {
    mem.writes=0;
    f.on_frame(false); f.on_ui_frame(ui);
    assert(ui.hss.aim==label && mem.writes==0);
    assert(ui.hss.aim_coords[0]==0 && ui.hss.aim_confidence.empty());
  };
  // Holding Hookshot without its use input: no prediction/diagnostic prompt.
  static unsigned poses,results,checks;
  poses=results=checks=0;
  test::fake_log().printed=[](std::string_view line) noexcept {
    if (line.starts_with("HSS history: POSE")) ++poses;
    if (line.starts_with("HSS history: RESULT")) { ++results; assert(line.find("contact=unavailable")!=std::string_view::npos); }
    if (line.starts_with("HSS history: CHECKS")) ++checks;
  };
  const auto* rejected=action(f,"rejected body logs","HSS diagnostic logging");
  assert(rejected && !rejected->read() && !f.log_rejected_bodies);
  rejected->write(true); assert(f.log_rejected_bodies);
  rejected->write(false); assert(!f.log_rejected_bodies);
  action(f,"aim history logs","HSS diagnostic logging")->write(true);
  check("aim hookshot");
  assert(poses==0 && results==0 && checks==0);
  input.remote_active=true;
  input.remote_buttons=platform::btn::ZR;
  // Native execution is unavailable on desktop, but both force settings
  // must get the same prerequisite label when actual aim is held.
  check("native unavailable");
  assert(poses==1 && results==1 && checks==1);
  action(f,kHit)->write(true);
  check("native unavailable");
  assert(poses==1 && results==1 && checks==1); // same game frame
  action(f,kHit)->write(false);
  input.remote_buttons=platform::btn::ZR|B;
  check("aim hookshot");
  input.remote_buttons=0;
  check("aim hookshot");
  input.remote_buttons=platform::btn::ZR;
  check("native unavailable");
  put<i32>(objects+0x28+0x1c,1);
  check("longshot unsupported");
  test::fake_log().printed=nullptr;
  input.remote_buttons=0;
  check("aim hookshot");
  put<i32>(objects+0x28+0x1c,0);
  input.remote_buttons=platform::btn::ZR;
  check("native unavailable");
  input={};
  std::puts("test_hsstore: held vs aiming, force-independent HUD, and preallocated Longshot record");
}

void test_aim_pause_bridge() {
  using features::HssPauseAimCache;
  HssPauseAimCache c;
  constexpr uptr rec=0x1000, bullet=0x2000, set=0x3000;
  const Vec3 p{1,2,3};
  c.remember({p,{0.075f,0.2f},HssAimContact::SampledHookable,4,100,rec,bullet,set});
  assert(!c.reuse(100,p,rec,bullet,set)); // never a general aim fallback
  assert(c.freeze(101,rec,bullet,set,p));
  assert(c.freeze(700,rec,bullet,set,p)); // indefinitely while paused
  c.resume(701);
  assert(c.reuse(701,p,rec,bullet,set));
  assert(c.sample->outcome==HssAimContact::SampledHookable && c.sample->boundary==4);
  assert(c.freeze(701,rec,bullet,set,p)); // L/R released/repressed on same frame
  c.resume(701);
  assert(c.reuse(702,p,rec,bullet,set));
  assert(!c.reuse(702,p+Vec3{0.02f,0,0},rec,bullet,set));
  assert(!c.reuse(702,p,rec,bullet+8,set));
  assert(!c.reuse(704,p,rec,bullet,set));
  c.resume(704);
  assert(!c.sample);
  c.remember({p,{0.075f,0.2f},HssAimContact::Clank,0,710,rec,bullet,set});
  assert(!c.freeze(715,rec,bullet,set,p)); // not aiming recently
  std::puts("test_hsstore: pause result bridge, same-frame reopen, movement, identity and timeout");
}

void test_aim_predictor() {
  setup();
  HsStoreFeature f;
  const auto w = weapon(1);
  const auto& env = active_env();
  const Vec3 dir{0.1f, 0.2f, 0.3f}, query_origin{1.0f, 2.0f, 3.0f};
  put(w.rec + 0x7C, dir);
  put(w.cached + kRecTarget, kAfter);
  put(w.query + 0x4C, query_origin);
  put(w.query + 0x58, dir);
  put<u32>(w.query + 0xD0, 0x12345678u);
  mem.writes = 0;
  auto sample = read_hookshot_aim(env, w.key, true);
  assert(sample && sample->rec == w.rec && sample->ready == 1 && sample->active == 0);
  assert(dist_sq(sample->target, kAim) == 0 && dist_sq(sample->direction, dir) == 0);
  assert(sample->cached_target && dist_sq(*sample->cached_target, kAfter) == 0);
  assert(sample->query && sample->query->status == 1 && dist_sq(sample->query->origin, query_origin) == 0);
  assert(sample->bullet_enabled == 0 && !sample->bullet_contact && !sample->bullet_hookable);
  assert(mem.writes == 0);
  mem.fail_read = w.rec + 0x58;
  const auto unreadable_dump = read_hookshot_aim(env, w.key, true);
  assert(unreadable_dump && !unreadable_dump->record_words);
  const auto quiet_sample = read_hookshot_aim(env, w.key);
  assert(quiet_sample && quiet_sample->rec == w.rec && quiet_sample->native_bullet == sample->native_bullet);
  assert(!quiet_sample->record_words && !quiet_sample->query && !quiet_sample->cached_target && !quiet_sample->bullet_enabled);
  // Regression: after returning to the ground from a climb or fall the
  // record may still have ready=0. A disabled Hookshot controller is idle.
  mem.fail_read = 0;
  put<u8>(w.rec+kRecReady,0);
  const u8 old_flags=get<u8>(w.rec+0xD9);
  put<u8>(w.rec+0xD9,0x6A); // same as the ladder/fall logs
  mem.writes=0;
  const auto stale_ready=read_hookshot_aim(env,w.key);
  assert(stale_ready && stale_ready->bullet_enabled==0 && stale_ready->bullet_mode==2);
  HookshotAimSample idle=*stale_ready;
  // The mocked weapon has no native capsule shape; simulate validated
  // copied dimensions/identities independently of the game-memory fixture.
  idle.capsule=HssCapsuleGeometry{0.075f,0.2f};
  idle.native_actor=w.hook;
  idle.native_bullet=w.bullet;
  idle.native_body=w.body;
  idle.native_contact_set=w.bullet+0x100;
  assert(hookshot_aim_ready(idle));
  auto blocked=idle;
  blocked.active=1; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.state=2; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.bullet_enabled=1; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.bullet_enabled.reset(); assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.bullet_mode=4; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.bullet_mode.reset(); assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.native_contact_set=0; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.capsule.reset(); assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.key=kLongshotKey; assert(!hookshot_aim_ready(blocked));
  blocked=idle; blocked.ready=1; assert(hookshot_aim_ready(blocked));
  // Live storage and flight are still determined by the existing detector.
  assert(read_hookshot_storage(env,w.rec,false,false).state==HookshotStorage::Empty);
  assert(mem.writes==0);
  put<u8>(w.rec+kRecReady,1);
  put<u8>(w.rec+0xD9,old_flags);
  mem.writes=0;
  mem.fail_read = w.query + 0x4C;
  sample = read_hookshot_aim(env, w.key, true);
  assert(sample && !sample->query);
  mem.fail_read = 0;
  assert(mem.writes == 0);

  // Predictor is opt-in, independent of the existing HUD and force toggles.
  static render::UiFrame ui;
  f.show_status = false;
  f.on_frame(false);
  f.on_ui_frame(ui);
  assert(ui.hss.aim.empty() && !ui.has_panels());
  assert(!f.show_predictor);
  assert(!action(f,"HSS native overlap test","scene interaction"));
  const auto* coords_toggle=action(f,"show predicted coordinates","scene interaction");
  assert(coords_toggle && !coords_toggle->read());
  coords_toggle->write(true); assert(f.show_aim_coordinates);
  const auto* confidence_toggle=action(f,"show confidence","scene interaction");
  assert(confidence_toggle && !confidence_toggle->read());
  confidence_toggle->write(true); assert(f.show_aim_confidence);
  auto* toggle = action(f, "HSS predictor", "scene interaction");
  assert(toggle);
  toggle->write(true);
  f.on_frame(false);
  f.on_ui_frame(ui);
  assert(ui.hss.aim == "aim hookshot" && ui.has_panels() && !ui.hss.visible);
  assert(ui.hss.aim_coords[0]==0 && ui.hss.aim_confidence.empty()); // no eligible estimate
  // Positive detail formatting and independent toggles, including ownership
  // when the published frame is copied to the renderer.
  render::HssFrame detail{};
  detail.aim="Contact: hookable";
  detail.set_aim_details(true,1.25f,-2.5f,3.75f,"Confidence: 7/7 checks");
  auto copy=detail;
  assert(std::string_view(copy.aim_coords.data())=="Aim X: 1.25   Y: -2.50   Z: 3.75");
  assert(copy.aim_confidence=="Confidence: 7/7 checks" && copy.aim_extra_lines()==2);
  detail.set_aim_details(false,1,2,3,"Confidence: uncertain");
  assert(detail.aim_coords[0]==0 && detail.aim_extra_lines()==1);
  detail.set_aim_details(true,1,2,3,{});
  assert(detail.aim_confidence.empty() && detail.aim_extra_lines()==1);
  detail.aim={};
  detail.set_aim_details(true,1,2,3,"Confidence: uncertain");
  assert(detail.aim_coords[0]==0 && detail.aim_confidence.empty() && detail.aim_extra_lines()==0);
  assert(copy.aim_extra_lines()==2);
  assert(mem.writes == 0 && f.have() == 0);
  tick(f, w, true, 0);
  f.on_ui_frame(ui);
  assert(ui.hss.aim == "shot" && mem.writes == 0);
  tick(f, w, true, 2);
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && f.have() == 0 && game_buttons() == 0);
  f.on_frame(true);
  f.on_ui_frame(ui);
  assert(ui.hss.aim == "paused");
  f.show_predictor = false;
  f.on_frame(false);
  f.on_ui_frame(ui);
  assert(ui.hss.aim.empty() && !ui.has_panels());
  assert(mem.writes == 0);
  set_active_env({&mem, mem.base, &kBuilds[1]});
  assert(!action(f, "HSS predictor", "scene interaction"));
  assert(!action(f,"show predicted coordinates","scene interaction"));
  assert(!action(f,"show confidence","scene interaction"));
  assert(!read_hookshot_aim(active_env(), w.key));
}

void test_existing_modes() {
  setup();
  HsStoreFeature f;
  f.show_status = true;
  f.show_status_coordinates = true;
  const auto w = weapon(0);
  f.on_frame(false);
  tick(f, w, true, 0);
  tick(f, w, true, 2);
  assert(game_buttons() == 0);
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && moves == 0 && f.have() == 0);
  action(f, kHit)->write(true);
  tick(f, w, true, 0);
  assert(get<u8>(mem.base + 0x3000 + off::kBaseHitLevel) == 2);
  arm_live(w, kAim);
  tick(f, w, false, 0);
  assert(f.have() == 1 && moves == 0);
  expect_hud(f, true, "X: 12.00   Y: 44.00   Z: 6.00");
  action(f, kLoad)->write(true);
  tick(f, w, true, 0);
  tick(f, w, true, 3);
  tick(f, w, false, 0, true);
  assert(mem.writes == 0 && f.have() == 0 && moves == 0);
  // A marker still selects the preferred weapon (Hookshot without Longshot in the pouch).
  const auto hook = weapon(1);
  bind_link(hook.rec + 0x38, link, 0);
  assert(f.set_storage_at(kAfter));
  assert(f.storage_held(hook.key) && !f.storage_held(w.key));
  expect_hud(f, true, "X: 1.00   Y: 5.00   Z: -9.00");
  assert(get<u32>(hook.rec + 0x48) == get<u32>(link + 0x18));
  set_active_env({&mem, mem.base, &kBuilds[1]});
  assert(!action(f, kLoad) && !action(f, kHit));
  assert(!action(f, "predict HSS wall", "scene interaction"));
  assert(set_hookshot_storage_at(active_env(), kFeet, w.key).error() == HookshotError::Unsupported);
}

}  // namespace

int main() {
  test_store(0);
  test_store(1);
  test_hud();
  test_live_detection();
  test_transition_probe();
  test_bad_sample();
  test_diagnostic_logging();
  test_accuracy_logging();
  for (usize i=0;i<2;++i) {
    if (i==0) test_water_storage_contact();
    test_legitimate_load_hss(i,false);
    test_legitimate_load_hss(i,true);
  }
  for (auto why:{RejectLegitimateLoad::NoSave,RejectLegitimateLoad::NormalFlight,
                 RejectLegitimateLoad::WrongPoint,RejectLegitimateLoad::Moved,
                 RejectLegitimateLoad::Disabled,RejectLegitimateLoad::Scene,
                 RejectLegitimateLoad::Restore,RejectLegitimateLoad::Timeout})
    test_legitimate_load_rejection(why);
  std::puts("test_hsstore: legitimate Load HSS save handshake, stale velocity, continuity and rejection tests passed");
  test_live_contacts(0);
  test_live_contacts(1);
  test_cancel_window();
  test_contacts_after_paused_edit();
  test_pause_and_release();
  for (Cancel why : {Cancel::Disabled, Cancel::Switched, Cancel::Restore, Cancel::Scene,
                     Cancel::Missing, Cancel::BadFeet, Cancel::NoBullet, Cancel::LateToggle})
    test_cancel(why);
  test_editor_points();
  test_editor_hotkey_chords();
  test_editor_hotkeys_keep_item_wheel();
  test_editor_menu_rows();
  test_existing_modes();
  test_aiming_and_body();
  test_native_capsule_decode();
  test_native_initialization();
  test_aim_weapon_ownership();
  test_aim_pause_bridge();
  test_aim_predictor();
  test_aim_estimate();
  test_two_bone_estimate();
  test_refined_release_pose();
  set_active_env({});
  std::puts("test_hsstore: both weapons, B tap, input guards, foot targets, consumption, version gating and HSS HUD passed");
  std::puts("test_hsstore: live controller, contact arrays/list, stale reads and shot result passed");
  std::puts("test_hsstore: read-only pre-release aim diagnostic and independent HUD passed");
}
