#include <algorithm>
#include <array>
#include <cstdio>
#include <span>

#include "app/runtime.hpp"

#include "app/binds.hpp"
#include "app/feature.hpp"
#include "app/job_queue.hpp"
#include "app/lang.hpp"
#include "app/remote.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/menu.hpp"
#include "app/ui/osk.hpp"
#include "build_info.hpp"
#include "features/debug/actors_menu.hpp"
#include "features/debug/flaglog.hpp"
#include "features/debug/frametrace.hpp"
#include "features/debug/freecam.hpp"
#include "features/debug/placer.hpp"
#include "features/link/hsstore.hpp"
#include "features/link/levitate.hpp"
#include "features/link/title.hpp"
#include "features/saves/savebackup.hpp"
#include "features/views/markers.hpp"
#include "features/views/trail.hpp"
#include "features/views/watches.hpp"
#include "game/builds.hpp"
#include "game/camera.hpp"
#include "game/env.hpp"
#include "game/game_patch.hpp"
#include "game/hookshot.hpp"
#include "game/hss_native_predictor.hpp"
#include "game/gamedata.hpp"
#include "game/link.hpp"
#include "game/nav_state.hpp"
#include "game/pause_mgr.hpp"
#include "game/patch_abi.hpp"
#include "platform/fs.hpp"
#include "platform/input.hpp"
#include "platform/log.hpp"
#include "platform/memory.hpp"
#include "platform/nn_sdk.hpp"
#include "platform/svc.hpp"
#include "render/ui_frame.hpp"
#include "render/game_font.hpp"
#include "render/game_image.hpp"
#include "render/nvn_hook.hpp"
#include "render/overlay3d.hpp"
#include "render/scene_depth.hpp"
#include "render/ui_shader.hpp"

namespace gz::app {

constinit RuntimeState g_runtime{};

namespace {

constexpr u32 kMod0Magic = 0x30444F4Du;
constexpr u32 kA64BOpcode = 0x14000000u;
constexpr u32 kA64BImm26Mask = 0x3FFFFFFu;

u32 encode_branch(uptr from, uptr to) noexcept {
  return kA64BOpcode | (static_cast<u32>((static_cast<isize>(to - from)) >> 2) & kA64BImm26Mask);
}

const game::BuildOffsets* detect_build(uptr nnmain_addr) noexcept {
  auto& mem = platform::safe_mem();
  for (const auto& build : game::kBuilds) {
    const uptr base = nnmain_addr - build.nnmain;
    auto mod0 = mem.read<u32>(base + 4u);
    if (!mod0.has_value() || *mod0 != build.mod0)
      continue;
    auto magic = mem.read<u32>(base + *mod0);
    if (magic.has_value() && *magic == kMod0Magic)
      return &build;
  }
  return nullptr;
}

const char* verify_patch(uptr main_base, const game::BuildOffsets& build) noexcept {
  auto& mem = platform::safe_mem();
  const uptr cave = main_base + build.cave_start;
  if (!mem.is_mapped(cave, 16, platform::MemPerm::Read))
    return "patch marker is not mapped";

  const auto* cave_bytes = reinterpret_cast<const u8*>(cave);
  for (usize i = 0; i < 8; ++i) {
    if (cave_bytes[i] != static_cast<u8>(game::kPatchMarker[i]))
      return "no ootgz patch in main: install the .ips next to subsdk9";
  }

  auto patch_ver = mem.read<u32>(cave + 8u);
  auto game_rev = mem.read<u32>(cave + 12u);
  if (!patch_ver.has_value() || *patch_ver != game::kPatchVersion || !game_rev.has_value() ||
      *game_rev != build.revision) {
    return "patch version or game revision mismatch: install the matching .ips";
  }

  const uptr site_addr = main_base + build.frame_site;
  const uptr stub_addr = main_base + build.cave_start + game::kStubOffset;
  auto site_insn = mem.read<u32>(site_addr);
  if (!site_insn.has_value() || *site_insn != encode_branch(site_addr, stub_addr))
    return "frame site not patched (another mod on the same site, e.g. ootmenu?)";

  const uptr slot = main_base + build.hook_slot;
  auto slot_val = mem.read<uptr>(slot);
  if (!mem.is_mapped(slot, sizeof(uptr), platform::MemPerm::ReadWrite) ||
      !slot_val.has_value() || *slot_val != 0) {
    return "hook slot in main's bss is unavailable";
  }
  return nullptr;
}

void log_hook(const char* err, const char* what) noexcept {
  std::array<char, 64> line{};
  std::snprintf(line.data(), line.size(), "%s %s", what, err ? "failed" : "installed");
  platform::log_raw(line.data());
  if (err)
    platform::log_raw(err);
}

void reset_binds() noexcept {
  binds().reset_defaults();
  render::post_notice("commands: back to their defaults");
}

void reload_language() noexcept {
  render::set_notice_translator({
      .text = [](std::string_view en) noexcept { return lang_table().translate(en); },
      .fmt = [](std::string_view en) noexcept { return lang_table().translate_fmt(en); },
  });
  const i32 idx = core_settings().lang_index;
  const std::string_view code =
      (idx >= 0 && static_cast<usize>(idx) < kLangCodes.size()) ? kLangCodes[idx] : "en";
  if (!lang_table().load_from_fs(platform::sd_fs(), code))
    core_settings().lang_index = 0;  // its file couldn't be read: english, and saved so
}

constinit FixedString<64> g_about_heading{};

constexpr std::array<std::string_view, 4> kSizeOptions = {
    "auto", "small (2x)", "medium (2.5x)", "large (3x)",
};
constexpr std::array<i32, 4> kSizeValues = {0, 32, 40, 48};

constexpr std::array<std::string_view, static_cast<usize>(gz::render::MenuPosition::COUNT)> kMenuPositionOptions = {
  "top-left", "top-right", "bottom-left", "bottom-right", "centered", "under d-pad", "under ZR",
};

constexpr std::array<std::string_view, 11> kOpacityOptions = {
    "0%", "10%", "20%", "30%", "40%", "50%", "60%", "70%", "80%", "90%", "100%",
};

// A top menu category and the submenus registered under it before the features add theirs.
struct RootCategory {
  std::string_view name;
  std::span<const std::string_view> pages;
};

// (link > equips is an action of link_menu's, opening its picker: not a page)
constexpr std::array<std::string_view, 5> kLinkPages = {
    "status", "scene interaction", "position", "actions", "lank / lonk mode (beta)",
};
constexpr std::array<std::string_view, 2> kSavePages = {"save management", "memfiles"};
constexpr std::array<std::string_view, 5> kSettingsPages = {
    "menu settings", "input display", "levitate", "frame advance", "rebind commands",
};

// The root categories in display order.
constexpr std::array<RootCategory, 10> kRootCategories = {{
    {"link", kLinkPages},
    {"warps", {}},
    {"scene", {}},
    {"cheats", {}},
    {"inventory", {}},
    {"watches", {}},
    {"save / memfile management", kSavePages},
    {"debug", {}},
    {"settings", kSettingsPages},
    {"about", {}},
}};

void register_root_categories(MenuBuilder& root) noexcept {
  constexpr auto noop = [](MenuBuilder&) noexcept {};
  for (const RootCategory& c : kRootCategories) {
    root.submenu(c.name, [&c, noop](MenuBuilder& cat) noexcept {
      for (const std::string_view page : c.pages) {
        // beta: only where the game's file hooks went in (lank.cpp's on_menu adds it then)
        if (page == "lank / lonk mode (beta)" && !game::game_patch_available())
          continue;
        cat.submenu(page, noop);
      }
    });
  }
}

// The languages the menu offers: English and those whose file was found, and each one's index in
// kLangCodes.
constinit std::array<std::string_view, kLangCodes.size()> g_lang_menu_names{};
constinit std::array<i32, kLangCodes.size()> g_lang_menu_codes{};
constinit usize g_lang_menu_count = 0;

void find_menu_languages() noexcept {
  const auto names = lang_names();
  g_lang_menu_count = 0;
  for (usize i = 0; i < kLangCodes.size() && i < names.size(); ++i) {
    if (!lang_found(i))
      continue;
    g_lang_menu_names[g_lang_menu_count] = names[i];
    g_lang_menu_codes[g_lang_menu_count] = static_cast<i32>(i);
    ++g_lang_menu_count;
  }
}

void build_menu_settings(MenuBuilder& ms_sub) noexcept {
  auto& cs = core_settings();
  find_menu_languages();
  ms_sub
      .choice(
          "language",
          []() noexcept -> i32 {
            for (usize i = 0; i < g_lang_menu_count; ++i) {
              if (g_lang_menu_codes[i] == core_settings().lang_index)
                return static_cast<i32>(i);
            }
            return 0;
          },
          [](i32 i) noexcept {
            core_settings().lang_index =
                (i >= 0 && static_cast<usize>(i) < g_lang_menu_count) ? g_lang_menu_codes[static_cast<usize>(i)] : 0;
          },
          std::span<const std::string_view>(g_lang_menu_names.data(), g_lang_menu_count),
          []() noexcept { reload_language(); })
      .hint("files in sd:/sloperinaGZ/lang (see lang/template.json)")
      .choice(
          "size",
          []() noexcept -> i32 {
            const i32 sc = core_settings().menu_scale;
            return (sc == 32 || sc == 2) ? 1 : sc == 40 ? 2 : (sc == 48 || sc == 3) ? 3 : 0;
          },
          [](i32 i) noexcept { core_settings().menu_scale = kSizeValues[static_cast<usize>(i)]; },
          kSizeOptions, {})
      .hint("text size of the menu, watches and log (auto: for the screen)")
      .choice(
          "menu position",
          []() noexcept { return static_cast<i32>(std::to_underlying(core_settings().menu_position)); },
          [](i32 i) noexcept {
            if (i >= 0 && static_cast<usize>(i) < kMenuPositionOptions.size())
              core_settings().menu_position = static_cast<render::MenuPosition>(i);
          },
          kMenuPositionOptions, {})
      .choice(
          "background opacity",
          []() noexcept { return std::clamp(core_settings().menu_opacity / 10, 0, 10); },
          [](i32 i) noexcept { core_settings().menu_opacity = i * 10; }, kOpacityOptions, {})
      .hint("the backdrop's opacity")
      .setting_toggle("hide in game menus", cs.hide_in_game_menus)
      .hint("no watches, input display or log over the game's pause screen and map")
      .setting_toggle("hide over item wheel", cs.hide_over_item_wheel)
      .hint("no watches, input display or log while the game's item wheel is up")
      .setting_toggle("hide world overlays over item wheel", cs.hide_world_over_item_wheel)
      .hint("air walls, void out, save positions and hook fade out while the item wheel is up (off: they stay as they were when it opened)")
      .log_label("hide world overlays over item wheel:")
      .setting_toggle("watches while exploring", cs.watches_while_exploring)
      .hint("keep the watches on screen in the explorer, browsing actors, placing and the free camera")
      .setting_toggle("input display while exploring", cs.input_display_while_exploring)
      .hint("keep the input display on screen in the explorer, browsing actors, placing and the free camera")
      .setting_toggle("switch keyboard", cs.system_keyboard)
      .hint("name things with the Switch's own keyboard (stick, L/R cursor, B delete, + done; the game waits meanwhile); off: sloperinaGZ's")
      .log_label("switch keyboard:")
      .setting_toggle("watch box header", cs.watch_box_header)
      .hint("a small \"watches\" header over the watches box, underlined");
}

void build_frame_advance_settings(MenuBuilder& fa) noexcept {
  auto& cs = core_settings();
  fa.heading("frame advance options")
      .setting_toggle("enabled", cs.frame_advance)
      .hint("in game, tap {advance}: pause; tap: a frame; hold: frames; {run}: run (settings > rebind commands)")
      .log_label("frame advance")
      .setting_toggle("in pause screen", cs.frame_advance_in_pause)
      .hint("lets {advance} start frame advance in the game's pause screen (off: the game gets it)")
      .log_label("frame advance in pause screen")
      .setting_toggle("pause icon", cs.pause_display)
      .hint("gz's pause display at the top left while paused")
      .end_group();
}

void build_rebind_commands(MenuBuilder& rb) noexcept {
  for (usize g = 0; g < kCommandGroupCount; ++g) {
    rb.heading(kCommandGroupNames[g]);
    for (const CommandMeta& meta : kCommandMeta) {
      if (std::to_underlying(meta.group) == g)
        rb.bind_item(meta.id);
    }
  }
  rb.end_group()
      .action("restore defaults", reset_binds)
      .hint("L: every command back to its default (gz's buttons)");
}

void build_settings(MenuBuilder& sub) noexcept {
  auto& cs = core_settings();
  sub.submenu("menu settings", build_menu_settings)
      .submenu("frame advance", build_frame_advance_settings)
      .submenu("rebind commands", build_rebind_commands);
  sub.setting_toggle("remote control", cs.remote_control)
      .hint("run the scripts a tool writes to sloperinaGZ/remote/cmd.txt on the SD card (tools/remote.py)")
      .log_label("remote control:");
}

void build_about(MenuBuilder& about) noexcept {
  about.heading(g_about_heading.view())
      .dynamic_value("",
                     [](StringSink& out) noexcept {
                       std::array<char, 96> buf{};
                       std::snprintf(buf.data(), buf.size(),
                                     lang_table().translate_fmt("Build Date: %s").data(), kBuildWhen);
                       out.cat(std::string_view(buf.data()));
                     })
      .indent(0)
      .end_group()
      .blank()
      .label("practicerom.com/oothd")
      .blank();
}

void build_menu_tree() noexcept {
  g_about_heading.assign("sloperinaGZ - ");
  g_about_heading.cat(kBuildVersion);

  auto& ms = menu_system();
  ms.reset();
  MenuBuilder root(ms, ms.root_page());
  register_root_categories(root);
  for_each_feature([&](Feature& f) { f.on_menu(root); });
  root.submenu("settings", build_settings).submenu("about", build_about);
  root.back("close");
  ms.finalize_pages();
}

// gz's start-up splash (bottom right): shown for 8 s from the settings' load, in the notices' place.
constexpr i32 kSplashFrames = 8 * 60;
constexpr i32 kSplashFadeFrames = 30;
constinit i32 g_splash_frames = 0;  // left to show
constinit FixedString<64> g_splash_date{};
constinit FixedString<96> g_splash_prompt{};

void start_splash() noexcept {
  std::array<char, 96> buf{};
  std::snprintf(buf.data(), buf.size(), lang_table().translate_fmt("Build Date: %s").data(), kBuildWhen);
  g_splash_date.assign(buf.data());
  const auto bind = format_bind(binds().bind(Command::MenuOpen));  // the settings are loaded by now
  std::snprintf(buf.data(), buf.size(), lang_table().translate_fmt("%s: open the menu").data(), bind.c_str());
  g_splash_prompt.assign(buf.data());
  g_splash_frames = kSplashFrames;
}

void first_frame() noexcept {
  (void)load_settings(platform::sd_fs());
  reload_language();
  (void)render::game_font_load();
  (void)render::ui_shader_load();
  platform::log_printf("running on game %.*s (patch v%d, main %#lx)",
                       static_cast<int>(g_runtime.build->version.size()), g_runtime.build->version.data(),
                       static_cast<int>(game::kPatchVersion), static_cast<unsigned long>(g_runtime.main_base));
  for_each_feature([](Feature& f) { f.on_init(); });
  build_menu_tree();
  start_splash();
}

bool menu_has_input(MenuSystem& ms) noexcept { return ms.is_open() || ui::osk().active(); }

bool placer_on() noexcept { return features::placer_feature().mode != features::PlacerMode::Off; }
bool freecam_on() noexcept { return features::freecam_feature().enabled; }

// Which commands apply, before the controller is read: the menu's own while it's open, the rest
// while it's closed; frame advance's while it's on (run also with the menu open: it's how a paused
// game goes on); levitate's toggle while levitate is. Showing the menu always. While the actor placer
// or browser has the controller, or the free camera, none of the others: their buttons are their own
// until B leaves them (the free camera's bind still turns it off).
void command_context(BindManager& bm, bool open) noexcept {
  const auto& cs = core_settings();
  const bool placing = (placer_on() || freecam_on()) && !open;
  for (const CommandMeta& meta : kCommandMeta)
    bm.set_enabled(meta.id, meta.group == CommandGroup::Menu ? open : !open && !placing);
  const bool hss_editor_enabled = !open && !placing && game::hookshot_apply_supported(game::active_env());
  for (const auto cmd : kHssEditorCommands)
    bm.set_enabled(cmd, hss_editor_enabled);
  bm.set_enabled(Command::MenuOpen, true);
  bm.set_enabled(Command::FrameAdvance, cs.frame_advance && !open && !placer_on());  // (the free camera's too)
  bm.set_enabled(Command::FrameRun, cs.frame_advance && !placing);
  bm.set_enabled(Command::Levitate, features::levitate_feature().enabled && !open && !placing);
  bm.set_enabled(Command::Freecam, !open);  // its own bind turns it off again
}

// Opens, closes and drives the menu (or the on-screen keyboard).
void menu_controls(BindManager& bm, MenuSystem& ms, const platform::NpadInput& inp) noexcept {
  bool toggled = false;
  if (!bm.is_recording() && bm.triggered(Command::MenuOpen)) {
    ms.toggle_open();  // the open command toggles it
    toggled = true;
  }
  if (ui::osk().active())
    (void)ui::osk().update_binds(bm);
  else if (ms.is_open() && !toggled)
    ms.handle_binds(bm, inp.held(), inp.pressed());
}

void close_menu(MenuSystem& ms) noexcept {
  ui::osk().close();
  ms.set_open(false);
}

// --- Frame advance ---------------------------------------------------------------------------
//
// With it on (settings > frame advance), a tap of its command (L unless rebound; menu closed)
// pauses the game: this hook holds the game's thread, as a debugger's breakpoint would. While held,
// a tap lets one frame through, holding it lets frames through one after another, and run again
// (L + L3) lets it run; the menu still works, and the game's last picture is presented with the
// menu and overlays drawn on it afresh. A bind of one button is never seen by the game while it's
// on. A press that another button cancels (a shortcut starting with the same button) isn't a tap.
// While the game's own pause is on, the button is the game's and can't start frame advance, unless
// "in pause screen" is ticked; once held, stepping into the pause screen still works. What's
// pressed while held reaches the game on the frame let through. A camera tool (the free camera,
// the placer) needs frames drawn: while one is on, the game runs with its world stopped by the
// PauseMgr instead of being held.

// Held (not as a shortcut) this long, the button advances a frame every kFaRepeatMs until let go.
constexpr u64 kFaHoldMs = 400;
constexpr u64 kFaRepeatMs = 66;
// While the menu is open, on the frame it closes, until the button is let go and for this long
// after, the button isn't frame advance's (the menu uses it too).
constexpr u64 kFaAfterMenuMs = 250;
// While held, how long to sleep between polls of the controller (about one 60 Hz frame).
constexpr i64 kFaPollNs = 16 * 1000 * 1000;

struct FrameAdvanceState {
  bool paused = false;
  bool by_remote = false;     // held by a script's pause or step, frame advance's setting aside
  bool button_down = false;   // the button went down and hasn't been let go yet
  bool not_a_tap = false;     // something else was pressed while it was down
  bool repeating = false;     // held long enough that it's stepping frames on its own
  bool menu_was_open = false;  // the menu was open at the start of this frame
  bool blocked_after_menu = false;
  bool tools_frozen = false;   // a camera tool: the world stopped instead of the game held
  bool tools_ending = false;   // the tool was left: one more frame, so the picture held is the game's
  bool tools_stepped = false;  // the button, with the free camera: this frame plays, the world going
  u64 button_down_at = 0;
  u64 last_repeat_at = 0;
  u64 menu_closed_at = 0;
  u32 buffered_buttons = 0;
  platform::StickOverride buffered_sticks{};
};

constinit FrameAdvanceState g_fa{};

constexpr i32 kFaStickDeadzone = 6000;
constexpr u32 kFaButtonBits = 0xFFFFu;  // the buttons, not the stick-direction bits above them

enum class FaEvent : u8 {
  Nothing,
  Tap,     // pressed and let go on its own
  Run,     // run again
  Repeat,  // held while paused: another frame
};

FaEvent fa_read_button(const BindManager& bm, u32 held, bool menu_open) noexcept {
  const u32 button = bm.mask(Command::FrameAdvance);
  const u64 ticks_per_ms = platform::svc::tick_freq() / 1000;
  const u64 now = platform::svc::tick();

  // the menu's, the placer's (its L and R are its own); the free camera's only with frame advance off
  if (menu_open || g_fa.menu_was_open || placer_on() || (freecam_on() && !core_settings().frame_advance)) {
    g_fa.button_down = false;
    g_fa.blocked_after_menu = true;
    g_fa.menu_closed_at = now;
    return FaEvent::Nothing;
  }
  if (g_fa.blocked_after_menu) {
    if ((held & button) != 0 || now - g_fa.menu_closed_at < kFaAfterMenuMs * ticks_per_ms)
      return FaEvent::Nothing;
    g_fa.blocked_after_menu = false;
  }

  if (bm.triggered(Command::FrameRun)) {
    g_fa.not_a_tap = true;
    return FaEvent::Run;
  }
  if (bm.triggered(Command::FrameAdvance)) {
    g_fa.button_down = true;
    g_fa.not_a_tap = false;
    g_fa.button_down_at = platform::svc::tick();
    g_fa.repeating = false;
  }
  if (!g_fa.button_down)
    return FaEvent::Nothing;
  if (bm.cancelled(Command::FrameAdvance))  // another button: a shortcut, or the run command
    g_fa.not_a_tap = true;

  if (!bm.active(Command::FrameAdvance)) {
    if (g_fa.not_a_tap && (held & button) != 0)
      return FaEvent::Nothing;  // after a shortcut: over once its buttons are let go
    const bool tap = !g_fa.not_a_tap && !g_fa.repeating;  // a hold already advanced: no extra frame
    g_fa.button_down = false;
    g_fa.repeating = false;
    return tap ? FaEvent::Tap : FaEvent::Nothing;
  }

  // Held: after kFaHoldMs, a frame every kFaRepeatMs (only while paused).
  const bool held_long_enough = now - g_fa.button_down_at >= kFaHoldMs * ticks_per_ms;
  const bool repeat_due = !g_fa.repeating || now - g_fa.last_repeat_at >= kFaRepeatMs * ticks_per_ms;
  if (g_fa.paused && !g_fa.not_a_tap && held_long_enough && repeat_due) {
    g_fa.repeating = true;
    g_fa.last_repeat_at = now;
    return FaEvent::Repeat;
  }
  return FaEvent::Nothing;
}

// What's pressed while held goes to the game on the frame let through: every button pressed (not
// frame advance's, nor run's while they're all held), and each stick's last direction away from
// the middle.
void fa_buffer_input(const platform::NpadInput& inp, const BindManager& bm, bool menu_open) noexcept {
  if (menu_open)  // what's pressed for the menu isn't for the game
    return;
  const u32 held = inp.held();
  u32 for_game = held & ~bm.mask(Command::FrameAdvance) & kFaButtonBits;
  if (bm.held(Command::FrameRun, held))
    for_game &= ~bm.mask(Command::FrameRun);  // "run", not something for the game
  g_fa.buffered_buttons |= for_game;

  auto deflected = [](i32 x, i32 y) noexcept {
    return x > kFaStickDeadzone || x < -kFaStickDeadzone || y > kFaStickDeadzone ||
           y < -kFaStickDeadzone;
  };
  const auto st = inp.sticks();
  auto& buf = g_fa.buffered_sticks;
  if (deflected(st.lx, st.ly)) {
    buf.left = true;
    buf.values.lx = st.lx;
    buf.values.ly = st.ly;
  }
  if (deflected(st.rx, st.ry)) {
    buf.right = true;
    buf.values.rx = st.rx;
    buf.values.ry = st.ry;
  }
}

// Hands the buffered input to the game for the one frame let through.
void fa_release_buffered_input(platform::InputArbitrator& arb) noexcept {
  arb.force_buttons = g_fa.buffered_buttons;
  arb.force_sticks = g_fa.buffered_sticks;
  arb.force_active = g_fa.buffered_buttons != 0 || g_fa.buffered_sticks.left ||
                     g_fa.buffered_sticks.right;
}

bool game_paused() noexcept {
  const auto gd = game::active_gamedata();
  return gd.has_value() && gd->game_paused();
}

// The pause icon as frame advance sets it, on the picture published last (the game presents after
// this hook returns).
void show_pause_icon(bool on) noexcept {
  auto& buf = render::ui_frame_channel().write_buf_carry();
  buf.pause_icon.visible = on && core_settings().pause_display;
  buf.pause_icon.stepping = false;
  render::ui_frame_channel().publish();
}

void fa_unpause() noexcept {
  g_fa.paused = false;
  show_pause_icon(false);
}

bool fa_tool_wanted() noexcept { return placer_on() || freecam_on(); }

// fa_frame's first step: true while this frame goes through with the world stopped for a tool.
bool fa_tools_frame(BindManager& bm, platform::NpadInput& inp, bool menu_open) noexcept {
  if (!g_fa.tools_frozen)
    return false;
  const auto& cs = core_settings();
  if (g_fa.tools_stepped) {  // the frame let through has played: stopped again (at once: the next is)
    (void)game::pause_freeze(true);
    g_fa.tools_stepped = false;
  }
  // a script's run lets frame advance go (run again's bind waits: its L3 is the free camera's)
  if (g_fa.paused && (cs.frame_advance || g_fa.by_remote) && remote_controller().take_run())
    fa_unpause();
  if (g_fa.paused && (cs.frame_advance || g_fa.by_remote) && fa_tool_wanted()) {
    g_fa.tools_ending = false;
    // With the free camera (not the placer, whose L and R are its own), the button works as while
    // held: a tap lets one frame play, held they play one after another; the world goes for that
    // one frame (the freeze lowered now and raised again at the next frame's hook).
    if (cs.frame_advance && freecam_on() && !placer_on()) {
      if (bind_length(bm.bind(Command::FrameAdvance)) == 1)
        inp.arbitrator().hide_from_game |= bm.mask(Command::FrameAdvance);
      const FaEvent event = fa_read_button(bm, inp.held(), menu_open);
      if ((event == FaEvent::Tap || event == FaEvent::Repeat) && game::pause_freeze(false))
        g_fa.tools_stepped = true;
    }
    return true;
  }
  if (g_fa.paused && !g_fa.tools_ending) {
    g_fa.tools_ending = true;
    return true;
  }
  (void)game::pause_freeze(false);
  g_fa.tools_frozen = g_fa.tools_ending = false;
  platform::log_printf("frame advance: the camera tool is done: held again");
  return false;
}

// The debugging captures the render thread made, written on the game's thread before a script's
// lines are read, also while the game is held and with remote control off.
void write_captures() noexcept { features::frametrace_feature().on_frame(false); }

void publish_ui_frame(MenuSystem& ms) noexcept;

// Holds the game's thread here while paused, running the menu and the panels, until a frame is let
// through or the game is set running again.
void fa_hold_game(platform::NpadInput& inp, BindManager& bm, MenuSystem& ms) noexcept {
  auto& arb = inp.arbitrator();
  auto& remote = remote_controller();
  auto& fs = platform::sd_fs();
  const u32 presents_at_start = render::nvn_presents();
  const u32 held_at_start = render::nvn_held_presents();
  const u64 paused_at = platform::svc::tick();
  bool logged = false;
  bool shown = false;  // our own presents are getting the menu and panels onto the screen
  // The frame let through has been played: its buffered input is done with.
  arb.force_active = false;
  g_fa.buffered_buttons = 0;
  g_fa.buffered_sticks.left = false;
  g_fa.buffered_sticks.right = false;
  // The game presents nothing while it's held here, so the last frame let through is presented by
  // us (nvn_present_held), with the menu and panels drawn afresh on it each time.
  show_pause_icon(true);
  if (remote.take_step())  // a script's step of several frames: the next goes straight through
    return;
  for (;;) {
    platform::svc::sleep_ns(kFaPollNs);
    platform::safe_mem().begin_frame();
    command_context(bm, menu_has_input(ms));
    inp.update();
    bm.update(inp.held());
    // A script's lines run while the game is held too: its step lets a frame through, with its own
    // input; its run, or remote control turned off while it holds the game, lets the game go on.
    write_captures();
    remote.tick(fs, arb, true);
    if (remote.take_run() ||
        (g_fa.by_remote && !core_settings().frame_advance && !core_settings().remote_control)) {
      fa_unpause();
      break;
    }
    if (remote.take_step())
      break;
    // Run again always runs, even with the menu open (it may share a button with it), checked before
    // the menu gets it. Without our presents a menu opened here can't be seen: it's closed.
    if (bm.triggered(Command::FrameRun)) {
      if (menu_has_input(ms) && !shown)
        close_menu(ms);
      g_fa.button_down = false;
      g_fa.repeating = false;
      g_fa.blocked_after_menu = true;  // letting go of the button isn't a tap
      g_fa.menu_closed_at = platform::svc::tick();
      fa_unpause();
      render::post_notice("frame advance: running");
      break;
    }
    menu_controls(bm, ms, inp);
    const bool open = menu_has_input(ms);
    features::actors_menu_feature().on_frame(open);
    // A camera tool (from the menu, or the free camera's bind): the game goes on with its world stopped.
    if (!open && bm.triggered(Command::Freecam)) {
      (void)features::freecam_feature().set_enabled(true);
      features::freecam_feature().on_input(arb);  // the game's controller is the camera's from now
    }
    if (fa_tool_wanted() && game::pause_freeze(true)) {
      g_fa.tools_frozen = true;
      g_fa.tools_ending = false;
      platform::log_printf("frame advance: a camera tool: the world stopped, the game drawing it");
      break;
    }
    // Return to title screen, chosen in the menu, by its bind or by a script: the game is let go to
    // leave play.
    if (bm.triggered(Command::Title))
      (void)features::title_feature().start();
    if (features::title_feature().active()) {
      if (menu_has_input(ms) && !shown)
        close_menu(ms);
      fa_unpause();
      break;
    }
    const FaEvent event = fa_read_button(bm, inp.held(), menu_has_input(ms));
    if (event == FaEvent::Run) {
      fa_unpause();
      render::post_notice("frame advance: running");
      break;
    }
    if (event == FaEvent::Tap || event == FaEvent::Repeat) {  // one frame, with what was pressed meanwhile
      fa_release_buffered_input(arb);
      break;
    }
    fa_buffer_input(inp, bm, menu_has_input(ms));
    features::watches_feature().on_frame(menu_has_input(ms));
    publish_ui_frame(ms);
    if (render::nvn_present_held())
      shown = true;
    settings_frame(fs, menu_has_input(ms));
    features::markers_feature().on_frame(menu_has_input(ms));
    settings_log_frame(fs);
    // is the picture still presented, by the game or by us?
    if (!logged && platform::svc::tick() - paused_at > platform::svc::tick_freq()) {
      logged = true;
      platform::log_printf("frame advance: %u presents by the game, %u of ours in the first second paused",
                           static_cast<unsigned>(render::nvn_presents() - presents_at_start),
                           static_cast<unsigned>(render::nvn_held_presents() - held_at_start));
    }
  }
}

// Last in the frame: whether frame advance pauses, holds or lets the game go.
void fa_frame(platform::NpadInput& inp, BindManager& bm, MenuSystem& ms) noexcept {
  const auto& cs = core_settings();
  auto& remote = remote_controller();
  auto& arb = inp.arbitrator();
  const bool open = menu_has_input(ms);
  if (fa_tools_frame(bm, inp, open)) {
    remote.paused_by_tool();
    return;
  }
  if (remote.take_pause() && !g_fa.paused) {  // a script's pause: as a tap of the button, below
    g_fa.paused = true;
    g_fa.by_remote = true;
    show_pause_icon(true);
    render::nvn_freeze(true);
    return;
  }
  if (!g_fa.paused)
    g_fa.by_remote = false;
  if (!cs.frame_advance && !g_fa.by_remote) {
    if (g_fa.paused)
      show_pause_icon(false);
    g_fa.paused = false;
    g_fa.button_down = false;
    arb.force_active = false;
    render::nvn_freeze(false);
    return;
  }
  if (!g_fa.paused && !cs.frame_advance_in_pause && game_paused()) {
    // The game's pause screen has the button (as when the menu is open): it isn't frame advance's
    // until the pause screen has closed and the button has been let go.
    g_fa.button_down = false;
    g_fa.blocked_after_menu = true;
    g_fa.menu_closed_at = platform::svc::tick();
    return;
  }
  if (cs.frame_advance && bind_length(bm.bind(Command::FrameAdvance)) == 1)  // a combo's stay the game's
    arb.hide_from_game |= bm.mask(Command::FrameAdvance);
  if (!g_fa.paused)
    arb.force_active = false;
  if (!g_fa.paused && cs.frame_advance && fa_read_button(bm, inp.held(), open) == FaEvent::Tap &&
      !features::title_feature().active()) {
    g_fa.paused = true;
    const auto advance = format_bind(bm.bind(Command::FrameAdvance));
    const auto run = format_bind(bm.bind(Command::FrameRun));
    render::post_noticef("frame advance: %s a frame, %s to run", advance.c_str(), run.c_str());
    // The game shows nothing new while it's held, so this frame is let through first, with the
    // pause icon on it: the screen shows the game is paused (and hasn't crashed). Held from the next.
    show_pause_icon(true);
    render::nvn_freeze(true);  // this frame's picture is kept as it's presented: drawn on while held
    return;
  }
  if (g_fa.paused) {
    fa_hold_game(inp, bm, ms);
    if (!g_fa.paused)
      render::nvn_freeze(false);  // running again: the picture's memory goes back
  }
}

// settings > menu settings > hide in game menus: the game's own menus are open, or opening.
// hide over item wheel: the item wheel, which pauses the same way but shows no menu screen.
bool hud_hidden() noexcept {
  const auto gd = game::active_gamedata();
  if (!gd.has_value() || (!gd->game_pausing() && !gd->game_paused()))
    return false;
  return gd->game_menu_screen() ? core_settings().hide_in_game_menus : core_settings().hide_over_item_wheel;
}

void publish_ui_frame(MenuSystem& ms) noexcept {
  const auto& cs = core_settings();
  const bool open = menu_has_input(ms);
  auto& ui_buf = render::ui_frame_channel().write_buf();
  ui_buf.opacity = static_cast<f32>(cs.menu_opacity) / 100.0f;
  ui_buf.scale_units = cs.menu_scale;
  ui_buf.pause_icon.visible = g_fa.paused && cs.pause_display;
  ui_buf.pause_icon.stepping = false;
  ui_buf.watches.visible = false;
  ui_buf.watches.show_header = cs.watch_box_header;
  ui_buf.watches.count = 0;
  ui_buf.input_display.visible = false;
  ui_buf.hss.visible = false;
  ui_buf.guide.visible = false;
  ui_buf.splash.visible = false;
  ui_buf.quick_pick.visible = false;
  ui_buf.log_notices.count = 0;
  if (ui::osk().active())
    ui::osk().render(ui_buf.menu);
  else
    ms.render(ui_buf.menu, cs.menu_scale);
  ui_buf.menu.menu_position = cs.menu_position;
  for_each_feature([&](Feature& f) { f.on_ui_frame(ui_buf); });

  // The splash in the notices' place while it's shown (they wait behind it, not ageing), even with
  // the menu open; then the notices.
  if (g_splash_frames > 0) {
    --g_splash_frames;
    ui_buf.splash.visible = true;
    ui_buf.splash.alpha = g_splash_frames >= kSplashFadeFrames
                              ? 1.0f
                              : static_cast<f32>(g_splash_frames) / static_cast<f32>(kSplashFadeFrames);
    copy_to_array(ui_buf.splash.title, g_about_heading.view());
    copy_to_array(ui_buf.splash.date, g_splash_date.view());
    copy_to_array(ui_buf.splash.url, "practicerom.com/oothd");
    copy_to_array(ui_buf.splash.prompt, g_splash_prompt.view());
  } else {
    render::tick_notices(ui_buf.log_notices);
  }

  // The game's HUD hidden (its menus, the item wheel): the watches, the input display and the
  // notices too, but not with the menu open (they can be moved then); built all the same, so the
  // notices age meanwhile.
  if (hud_hidden() && !open) {
    ui_buf.watches.visible = false;
    ui_buf.input_display.visible = false;
    ui_buf.hss.visible = false;
    ui_buf.splash.visible = false;
    ui_buf.log_notices.count = 0;
  }
  // settings > menu settings > watches / input display while exploring: left out while a camera
  // tool has the controller, unless kept; watches > show in free camera keeps the watches in the
  // free camera alone (the placer steers the free camera too: not that).
  const bool tool = (placer_on() || freecam_on()) && !open;
  const bool freecam_alone = freecam_on() && !placer_on();
  if (tool && !cs.watches_while_exploring &&
      !(freecam_alone && features::watches_feature().freecam_show_watches))
    ui_buf.watches.visible = false;
  if (tool && !cs.input_display_while_exploring)
    ui_buf.input_display.visible = false;
  render::ui_frame_channel().publish();
}

// The game's pause screen or map is up, or its item wheel with "hide world overlays over item
// wheel".
bool world_overlays_hidden() noexcept {
  const auto gd = game::active_gamedata();
  if (!gd.has_value() || !gd->game_paused())
    return false;
  return gd->game_menu_screen() || core_settings().hide_world_over_item_wheel;
}

// While paused, keep the last overlay frame and its scene depth. World overlays fade where hidden.
// The hookshot capsule stays visible over the item wheel and redraws after a storage edit.
constexpr f32 kOverlayFadeFrames = 20.0f;
constinit f32 g_ov_fade = 1.0f;
constinit f32 g_ov_hit_fade = 1.0f;
constinit bool g_ov_started = false;
constinit bool g_ov_was_paused = false;
constinit bool g_ov_cleared = false;  // an empty overlay frame is published while paused

f32 fade_toward(f32 v, bool up) noexcept {
  constexpr f32 kStep = 1.0f / kOverlayFadeFrames;
  return up ? std::min(1.0f, v + kStep) : std::max(0.0f, v - kStep);
}

void publish_overlay3d() noexcept {
  auto& ch = render::overlay3d_channel();
  bool is_pause = false;
  i32 pause_requests = 0;
  const auto gd = game::active_gamedata();
  const bool paused = gd.has_value() && gd->game_paused(&is_pause, &pause_requests);
  if (paused != g_ov_was_paused) {
    if (paused) {
      constexpr u32 kMenuScreen = 0x578D41E1u;
      const auto screen = gd->get_enum(kMenuScreen);
      platform::log_printf(
          "air walls: game paused (IsPause %d, GamePauseRequestCount %d, menu screen %s%#x): %s",
          is_pause ? 1 : 0, pause_requests, screen.has_value() ? "" : "unread ",
          static_cast<unsigned>(screen.value_or(0)), world_overlays_hidden() ? "hidden" : "still shown");
    }
    else
      platform::log_printf("air walls: game unpaused");
    g_ov_was_paused = paused;
  }

  if (paused && g_ov_started) {
    auto& hsstore = features::hsstore_feature();
    const bool keep_capsule = !gd->game_menu_screen() && hsstore.show_hookshot_hitbox;
    g_ov_fade = fade_toward(g_ov_fade, !world_overlays_hidden());
    g_ov_hit_fade = fade_toward(g_ov_hit_fade, false);
    render::scene_depth_set_keep_last(g_ov_fade > 0.0f || keep_capsule);
    if (g_ov_fade <= 0.0f && !keep_capsule) {
      if (g_ov_cleared)
        return;
      ch.write_buf().clear();
      g_ov_cleared = true;
      ch.publish();
      return;
    }
    auto& kept = ch.write_buf_carry();
    kept.fade = g_ov_fade;
    kept.hit_fade = g_ov_hit_fade;
    kept.keep_hookshot_capsule = keep_capsule;
    if (g_ov_fade <= 0.0f)
      kept.retain_hookshot_capsule();
    if (keep_capsule)
      hsstore.refresh_paused_capsule(kept);
    g_ov_cleared = false;
    ch.publish();
    return;
  }

  render::scene_depth_set_keep_last(false);
  g_ov_cleared = false;
  g_ov_fade = g_ov_started ? fade_toward(g_ov_fade, true) : 1.0f;
  g_ov_hit_fade = g_ov_started ? fade_toward(g_ov_hit_fade, true) : 1.0f;
  g_ov_started = true;

  auto& ov_list = ch.write_buf();
  ov_list.clear();
  ov_list.fade = g_ov_fade;
  ov_list.hit_fade = g_ov_hit_fade;
  render::Overlay3D ov(ov_list);
  if (auto vp = game::camera_view_proj(); vp.has_value())
    ov.set_camera(*vp);
  for_each_feature([&](Feature& f) {
    ov.set_hit(false);
    f.on_overlay(ov);
  });
  ov.set_hit(false);  // the last feature's lines and faces put in their places too
  ch.publish();
}

// The frame's steps in order (frame_order()); a feature's input flags are set right
// after its frame, from what that frame decided.
void run_frame_steps(MenuSystem& ms, platform::InputArbitrator& arb) noexcept {
  for (const FrameStep& step : frame_order()) {
    switch (step.kind) {
      case FrameStepKind::Frame:
        step.feature->on_frame(ms.is_open());
        step.feature->on_input(arb);
        break;
      case FrameStepKind::FrameEnd:
        step.feature->on_frame_end();
        break;
      case FrameStepKind::GamePatch:
        game::game_patch_frame();
        break;
      case FrameStepKind::Jobs:
        job_queue().tick();
        break;
      case FrameStepKind::GameImage:
        render::game_image_frame();
        break;
      case FrameStepKind::Settings:
        settings_frame(platform::sd_fs(), menu_has_input(ms));
        break;
      case FrameStepKind::LogFlush:
        settings_log_frame(platform::sd_fs());
        break;
    }
  }
}

void on_frame() noexcept {
  if (!g_runtime.started) {
    g_runtime.started = true;
    first_frame();
  }
  ++g_runtime.frames_run;

  platform::safe_mem().begin_frame();
  // What the game changed since the last frame, before this module changes anything.
  features::flaglog_feature().on_frame(false);
  auto& ms = menu_system();
  auto& bm = binds();
  auto& inp = platform::npad_input();
  auto& arb = inp.arbitrator();
  command_context(bm, menu_has_input(ms));
  inp.update();
  bm.update(inp.held());
  if (!g_fa.paused)
    arb.clear_force();
  // A script's lines, as if pressed or chosen now: before the menu and the features see the frame.
  write_captures();
  remote_controller().tick(platform::sd_fs(), arb);

  g_fa.menu_was_open = menu_has_input(ms);  // a press that closes the menu isn't frame advance's
  menu_controls(bm, ms, inp);

  arb.block_game = menu_has_input(ms);
  arb.hide_from_game = 0;
  arb.hide_from_all = 0;
  run_frame_steps(ms, arb);

  publish_ui_frame(ms);
  publish_overlay3d();

  // Last: the frame's work is done before the game is held.
  const bool was_paused = g_fa.paused;
  fa_frame(inp, bm, ms);
  if (was_paused)
    arb.block_game = menu_has_input(ms);  // the frame let through gets the controller
}

}  // namespace

const RuntimeState& runtime_state() noexcept { return g_runtime; }

}  // namespace gz::app

extern "C" {

using GdUnlockFn = gz::u64 (*)(void*);

__attribute__((used)) gz::u64 ootgz_frame_entry(void* lock) {
  const auto& rt = gz::app::runtime_state();
  auto unlock = reinterpret_cast<GdUnlockFn>(rt.main_base + rt.build->gd_unlock);
  const gz::u64 result = unlock(lock);
  gz::app::on_frame();
  return result;
}

__attribute__((used)) void ootgz_module_init() {
  const auto nnmain_addr = reinterpret_cast<gz::uptr>(&nnMain);
  const auto* build = gz::app::detect_build(nnmain_addr);
  if (!build) {
    gz::platform::log_raw("unsupported Ocarina of Time build");
    return;
  }

  const gz::uptr main_base = nnmain_addr - build->nnmain;
  if (const char* err = gz::app::verify_patch(main_base, *build)) {
    gz::platform::log_raw(err);
    return;
  }

  gz::app::g_runtime.build = build;
  gz::app::g_runtime.main_base = main_base;
  gz::game::set_active_env({&gz::platform::safe_mem(), main_base, build});
  // the game's frame counter, in each log line's stamp
  gz::platform::log_set_frame_counter([]() noexcept -> gz::u32 { return gz::game::frame_counter_direct(); });

  *reinterpret_cast<volatile gz::uptr*>(main_base + build->hook_slot) =
      reinterpret_cast<gz::uptr>(&ootgz_frame_entry);
  gz::platform::log_raw(build->version);
  gz::platform::log_raw("frame hook installed");
  gz::game::init_hss_predictor(gz::game::active_env());
  auto& trail = gz::features::trail_feature();  // before the hooks, as its checks are logged
  if (const char* terr = trail.on_module_init(main_base))
    gz::platform::log_raw(terr);

  // main's imports: NVN for drawing, nn::hid to hide input while the menu is open
  gz::app::log_hook(gz::render::nvn_hook_game(main_base), "NVN hook");
  // Game file patches are registered by features (lank) before main's nn::fs imports are wrapped.
  auto& savebackup = gz::features::savebackup_feature();
  gz::app::for_each_feature([main_base, &savebackup, &trail](gz::app::Feature& f) {
    if (&f == &savebackup || &f == &trail)
      return;
    if (const char* ferr = f.on_module_init(main_base))
      gz::platform::log_raw(ferr);
  });
  if (const char* err = gz::game::game_patch_hook_game(main_base))
    gz::platform::log_raw(err);
  gz::app::log_hook(gz::platform::npad_input().hook_game(main_base), "input hook");
  // nn::fs::CommitSaveData and nn::fs::Commit, for settings > back up saves
  gz::app::log_hook(savebackup.on_module_init(main_base), "save hook");
}

}  // extern "C"
