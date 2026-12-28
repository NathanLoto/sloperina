#include <cassert>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "app/binds.hpp"
#include "app/lang.hpp"
#include "app/settings.hpp"
#include "fakes/fake_fs.hpp"
#include "features/link/hsstore.hpp"
#include "features/link/levitate.hpp"
#include "features/saves/savebackup.hpp"
#include "features/scene/warp.hpp"
#include "features/views/hitview.hpp"
#include "features/views/interactview.hpp"
#include "features/views/watches.hpp"

using namespace gz;
using namespace gz::app;

namespace {

void put(test::FakeFileSystem& fs, std::string_view path, std::string_view text) {
  assert(fs.write_file(path, {reinterpret_cast<const u8*>(text.data()), text.size()}).has_value());
}

// The value of `key=` in an ini text (the last line wins), or nullopt.
std::optional<std::string> value_of(std::string_view text, std::string_view key) {
  std::optional<std::string> found;
  usize i = 0;
  while (i < text.size()) {
    usize end = text.find('\n', i);
    if (end == std::string_view::npos)
      end = text.size();
    const std::string_view line = text.substr(i, end - i);
    if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == '=')
      found = std::string(line.substr(key.size() + 1));
    i = end + 1;
  }
  return found;
}

void run_frames(test::FakeFileSystem& fs, int n, bool menu_open) {
  for (int i = 0; i < n; ++i)
    settings_frame(fs, menu_open);
}

void test_round_trip_and_debounce() {
  test::FakeFileSystem fs;
  assert(load_settings(fs).has_value());  // missing file is fine
  core_settings().menu_scale = 48;
  core_settings().menu_position = render::MenuPosition::BottomRight;
  core_settings().frame_advance = true;
  auto& hss = features::hsstore_feature();
  assert(!hss.show_status && !hss.show_status_coordinates);
  assert(!hss.show_overlay && !hss.show_hookshot_hitbox && !hss.show_predictor);
  assert(!hss.show_aim_coordinates && !hss.show_aim_confidence);
  hss.show_status = true;
  hss.show_status_coordinates = true;
  hss.show_overlay = true;
  hss.show_predictor = true;
  features::hsstore_feature().show_aim_coordinates = true;
  features::hsstore_feature().show_aim_confidence = true;
  features::hsstore_feature().show_hookshot_hitbox = true;
  binds().set_mask(Command::MenuOpen, btn::L | btn::R);

  assert(save_settings(fs).has_value());
  const auto saved = fs.read_text(kSettingsPath);
  assert(saved.find("menu_size=3\n") != std::string::npos);
  assert(saved.find("menu_position=3\n") != std::string::npos);
  assert(saved.find("frame_advance=1\n") != std::string::npos);
  assert(value_of(saved, "hookshot_status_shown") == "1");
  assert(!value_of(saved, "hookshot_predict_wall"));
  assert(value_of(saved,"hookshot_status_coordinates")=="1");
  assert(value_of(saved,"hookshot_hook_shown")=="1");
  assert(value_of(saved,"hookshot_aim_diagnostic")=="1");
  assert(value_of(saved,"hookshot_aim_coordinates")=="1");
  assert(value_of(saved,"hookshot_aim_confidence")=="1");
  assert(value_of(saved,"hookshot_body_hitbox_shown")=="1");

  core_settings().menu_scale = 32;
  core_settings().menu_position = render::MenuPosition::TopLeft;
  core_settings().frame_advance = false;
  hss.show_status = false;
  hss.show_status_coordinates = false;
  hss.show_overlay = false;
  hss.show_predictor = false;
  features::hsstore_feature().show_aim_coordinates = false;
  features::hsstore_feature().show_aim_confidence = false;
  features::hsstore_feature().show_hookshot_hitbox = false;
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  assert(core_settings().menu_scale == 48);
  assert(core_settings().menu_position == render::MenuPosition::BottomRight);
  assert(core_settings().frame_advance == true);
  assert(hss.show_status && hss.show_status_coordinates);
  assert(hss.show_overlay && hss.show_predictor);
  assert(features::hsstore_feature().show_aim_coordinates && features::hsstore_feature().show_aim_confidence);
  assert(features::hsstore_feature().show_hookshot_hitbox);
  assert(binds().mask(Command::MenuOpen) == (btn::L | btn::R));
  binds().reset_defaults();

  // A change while the menu is open waits until it closes; a bind change saves immediately.
  features::warp_feature().arrival_cutscenes = true;
  run_frames(fs, 120, false);
  assert(value_of(fs.read_text(kSettingsPath), "arrival_cutscenes") == "1");

  features::warp_feature().arrival_cutscenes = false;
  run_frames(fs, 300, true);
  assert(value_of(fs.read_text(kSettingsPath), "arrival_cutscenes") == "1");

  binds().set_bind(Command::Ragdoll, pack_bind(btn_idx::Y));
  run_frames(fs, 120, true);
  assert(value_of(fs.read_text(kSettingsPath), "arrival_cutscenes") == "0");
  assert(value_of(fs.read_text(kSettingsPath), "bind_ragdoll") == "Y");
  binds().reset_defaults();
}

void test_legacy_migration_and_clamping() {
  auto& cs = core_settings();
  auto& w = features::watches_feature();
  test::FakeFileSystem fs;
  // Version 0 file: CRLF, legacy keys, out-of-range/malformed values, leading whitespace, unknown key.
  put(fs, kSettingsPath,
      "frame_advance=1\r\nframe_advance_button=1\nlevitate_speed=20.5\nlevitate_move_speed=0\n"
      "opacity=55\nmenu_size=2\nmenu_position=99\nlevitate=2\nbind_menu=\nbind_freecam=unbound\nbind_return=nonsense\n"
      "watches=131079\nwatch_label_1=height\nwatch_position=6\nwatch_x=500\nwatch_y=1001\n"
      "input_display_position=4\ninput_display_style=7\nsave_backup_kinds=3\nhitbox_styles=201\n"
      "hitbox_collectables=5\ninteraction_range_parts=10\n levitate_through_walls=0\n"
      "language=es\narchive_folder= Any% run/Forest \nunknown_key=1\n");
  binds().reset_defaults();
  auto& lev = features::levitate_feature();
  lev.move_speed = 6;
  lev.no_collision = true;
  cs.menu_position = render::MenuPosition::UnderDPad;
  w.input_display_corner = 1;
  w.input_display_style = 1;
  features::savebackup_feature().backup_kinds = 1;
  assert(load_settings(fs).has_value());

  assert(!cs.frame_advance);  // version 0: frame advance off, once
  assert(binds().bind(Command::FrameAdvance) == *parse_bind("R"));
  assert(binds().bind(Command::FrameRun) == *parse_bind("R + L3"));
  assert(binds().bind(Command::MenuOpen) == kCommandMeta[0].default_bind);
  assert(binds().bind(Command::MenuReturn) == kCommandMeta[1].default_bind);
  assert(binds().bind(Command::Freecam) == *parse_bind("R + rs-up"));
  assert(lev.speed == 20 && lev.move_speed == 6 && lev.enabled && lev.no_collision);
  assert(cs.menu_opacity == 50 && cs.menu_scale == 40 && cs.lang_index == 0);
  assert(cs.menu_position == render::MenuPosition::UnderDPad);  // invalid persisted value leaves it unchanged
  using features::BuiltinWatch;
  assert(w.builtin_enabled(BuiltinWatch::X) && w.builtin_enabled(BuiltinWatch::Y) &&
         w.builtin_enabled(BuiltinWatch::Z) && w.builtin_enabled(BuiltinWatch::JsHeight));
  assert(!w.builtin_enabled(BuiltinWatch::Facing));
  assert(w.watches_corner == 6 && w.watches_x == 30 && w.watches_y == 600);
  assert(w.input_display_corner == 4 && w.input_display_style == 0);
  assert(features::savebackup_feature().backup_kinds == 1);
  assert(features::savebackup_feature().archive_folder() == " Any% run/Forest ");
  const auto& hv = features::hitview_feature();
  assert(hv.style[features::kHitAttack] == features::kHitOutline &&
         hv.style[features::kHitBump] == features::kHitFill &&
         hv.style[features::kHitInvincible] == features::kHitOff &&
         hv.style[features::kHitHurt] == features::kHitFill &&
         hv.style[features::kHitPickup] == features::kHitFill);
  const auto& iv = features::interactview_feature();
  assert(!iv.parts[0] && iv.parts[1] && !iv.parts[2] && iv.parts[3]);

  // Migrated from version 0: rewritten with the current version, old/unknown keys dropped.
  run_frames(fs, 120, false);
  const std::string out = fs.read_text(kSettingsPath);
  assert(value_of(out, "settings_version") == "6" && value_of(out, "frame_advance") == "0");
  assert(value_of(out, "watch_list") == "0:0:0,1:0:0,2:0:0,17:0:0");
  assert(value_of(out, "watch_label_1") == "height");
  assert(!value_of(out, "unknown_key") && !value_of(out, "frame_advance_button") &&
         !value_of(out, "watches"));

  // Language file present -> selected under its own ASCII-folded name.
  put(fs, "ootgz:/sloperinaGZ/lang/es.json", "{\"language\": \"Espa\xC3\xB1ol\", \"strings\": {}}");
  put(fs, kSettingsPath, "settings_version=2\nlanguage=es\n");
  assert(load_settings(fs).has_value());
  assert(kLangCodes[static_cast<usize>(cs.lang_index)] == "es");
  assert(lang_names()[static_cast<usize>(cs.lang_index)] == "Espanol");
  cs.lang_index = 0;
  run_frames(fs, 120, false);
  assert(value_of(fs.read_text(kSettingsPath), "language") == "en");
}

void test_hss_bind_migration() {
  test::FakeFileSystem fs;
  put(fs, kSettingsPath,
      "settings_version=3\nbind_ragdoll=unbound\nbind_hover=R3\n"
      "bind_hss_push=R3 + d-up\nbind_hss_decrease_step=R3 + d-left\n"
      "bind_hss_increase_step=R3 + d-right\nbind_hss_set_new_point=R3 + d-down\n");
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  const u32 push = btn::R | btn::X;
  const u32 point = push | btn::A;
  assert(binds().mask(Command::Ragdoll) == btn::R3);
  assert(binds().mask(Command::Hover) == btn::R3);
  assert(binds().mask(Command::HssPushForward) == (push | btn::DUp));
  assert(binds().mask(Command::HssDecreaseStep) == (point | btn::DLeft));
  assert(binds().mask(Command::HssIncreaseStep) == (point | btn::DRight));
  assert(binds().mask(Command::HssCreatePointHere) == (point | btn::DUp));
  assert(binds().mask(Command::HssSetPointAtLink) == (point | btn::DDown));
  run_frames(fs, 120, false);
  const auto saved = fs.read_text(kSettingsPath);
  assert(value_of(saved, "settings_version") == "6");
  assert(value_of(saved, "bind_ragdoll") == "R3");
  assert(value_of(saved, "bind_hss_push") == "R + X + d-up");

  put(fs, kSettingsPath,
      "settings_version=4\nbind_hss_push=R + A + X + d-up\n"
      "bind_hss_decrease_step=R + X + A + d-left\n"
      "bind_hss_increase_step=R + X + A + d-right\nbind_hss_set_new_point=R + X + A + d-down\n");
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  assert(binds().mask(Command::HssPushForward) == (push | btn::DUp));
  assert(binds().mask(Command::HssDecreaseStep) == (point | btn::DLeft));
  assert(binds().mask(Command::HssIncreaseStep) == (point | btn::DRight));
  assert(binds().mask(Command::HssCreatePointHere) == (point | btn::DUp));

  put(fs, kSettingsPath,
      "settings_version=5\nbind_hss_push=R + ZL + d-up\nbind_hss_push_backward=R + ZL + d-down\n"
      "bind_hss_push_left=R + ZL + d-left\nbind_hss_push_right=R + ZL + d-right\n"
      "bind_hss_decrease_step=R + ZR + d-left\nbind_hss_increase_step=L + d-right\n"
      "bind_hss_set_new_point=R + ZR + d-up\nbind_hss_set_point_at_link=R + ZR + d-down\n");
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  assert(binds().mask(Command::HssPushForward) == (push | btn::DUp));
  assert(binds().mask(Command::HssPushBackward) == (push | btn::DDown));
  assert(binds().mask(Command::HssPushLeft) == (push | btn::DLeft));
  assert(binds().mask(Command::HssPushRight) == (push | btn::DRight));
  assert(binds().mask(Command::HssDecreaseStep) == (point | btn::DLeft));
  assert(binds().mask(Command::HssIncreaseStep) == (btn::L | btn::DRight));
  assert(binds().mask(Command::HssCreatePointHere) == (point | btn::DUp));
  assert(binds().mask(Command::HssSetPointAtLink) == (point | btn::DDown));

  put(fs, kSettingsPath, "settings_version=3\nbind_ragdoll=Y\nbind_hss_push=L + d-up\n");
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  assert(binds().mask(Command::Ragdoll) == btn::Y);
  assert(binds().mask(Command::HssPushForward) == (btn::L | btn::DUp));

  put(fs, kSettingsPath, "settings_version=6\nbind_ragdoll=unbound\n");
  binds().reset_defaults();
  assert(load_settings(fs).has_value());
  assert(binds().bind(Command::Ragdoll) == kBindNone);
  binds().reset_defaults();
}

}  // namespace

int main() {
  test_round_trip_and_debounce();
  test_legacy_migration_and_clamping();
  test_hss_bind_migration();
  std::printf("test_settings: all checks passed\n");
  return 0;
}
