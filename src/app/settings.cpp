#include "app/settings.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <utility>

#include "app/binds.hpp"
#include "app/feature.hpp"
#include "app/lang.hpp"
#include "core/binary.hpp"
#include "core/containers.hpp"
#include "core/string.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

namespace gz::app {

namespace {

// Raised when an update changes what an existing file should mean; load_settings updates older files:
//   1: frame advance is off by default: off once in files from before (they all saved it on)
//   2: the free camera has a bind by default (R + rs-up): given it once in files from before that left it unbound
//   6: the HSS editor shortcuts use R + X for pushes and add A for step and point actions
constexpr i32 kSettingsVersion = 6;
constexpr usize kTextMax = 4096;  // the file's size limit, both ways
constexpr u32 kSaveGapFrames = 2 * 60;
constexpr u32 kLogGapFrames = 15;
constexpr usize kLogChunk = 16384;  // the most log text written at once

constexpr std::array<i32, 4> kMenuScales = {0, 32, 40, 48};  // menu_size 0..3

// The order the keys are written in; the binds follow (in command order), then watch_label_<n>,
// then keys of settings it doesn't have.
constexpr auto kFileOrder = std::to_array<std::string_view>({
    "settings_version", "cheats", "watch_list", "watches_shown", "watches_header", "watch_position",
    "watch_x", "watch_y", "opacity", "arrival_cutscenes", "levitate", "levitate_speed",
    "levitate_move_speed", "levitate_through_walls", "airwalls_shown", "airwalls_push",
    "airwalls_block", "airwalls_all", "savepos_shown", "savepos_load", "enemy_health", "language",
    "frame_advance", "frame_advance_in_pause", "pause_display", "menu_size", "menu_position", "input_display",
    "input_display_background", "input_display_parts", "input_display_style", "input_display_size",
    "input_display_position", "input_display_x", "input_display_y", "menu_style",
    "hide_in_game_menus", "hide_over_item_wheel", "save_backups", "save_backup_location",
    "save_backup_kinds", "flag_log", "flag_log_player_status", "flag_log_story",
    "hookshot_hook_shown", "voids_shown", "voids_ground", "voids_deadly", "voids_ring", "voids_shift",
    "voids_xray", "voids_areas", "voids_bounds", "input_display_attach", "archive_folder",
    "system_keyboard", "save_backup_hard_numbered", "remote_control", "hide_world_over_item_wheel",
    "explorer_take_link", "watches_while_exploring", "input_display_while_exploring",
    "watches_in_free_camera", "marker_beams", "markers_shown", "watch_label_", "",
});

// Read but never written: these settings start from their defaults at every start.
constexpr auto kNotWritten = std::to_array<std::string_view>({
    "airwalls_xray",         "enemy_health_xray",       "guard_vision",
    "guard_patrol_paths",    "interaction_ranges",      "interaction_range_parts",
    "hitboxes",              "hitbox_styles",           "hitbox_collectables",
    "hitboxes_link_only",    "hitboxes_through_walls",  "hitboxes_shield_guard",
});

constexpr std::string_view kWatchLabelKey = "watch_label_";

constinit CoreSettings g_core_settings{};

constinit bool g_mounted = false;
constinit u32 g_frames_since_save = 0;
constinit u32 g_frames_since_log = 0;

// The file's text as read or to be written; the settings' lines as last saved (compared with the
// settings' lines now to tell when to save); the binds saved (a changed bind is saved with the menu
// open). All in .bss, off the game's stack.
constinit std::array<char, kTextMax> g_text{};
constinit std::array<char, kTextMax> g_saved{};
constinit usize g_saved_len = 0;
constinit bool g_force_save = false;
constinit std::array<u32, kCommandCount> g_saved_binds{};
constinit std::array<char, kLogChunk> g_log_chunk{};

// The settings' "key=value\n" lines in the order they were visited.
struct StagedLine {
  u16 off = 0;
  u16 key_len = 0;
  u16 len = 0;  // with its '\n'
  bool emitted = false;
};
constinit std::array<char, kTextMax> g_stage{};
constinit usize g_stage_len = 0;
constinit FixedVec<StagedLine, 256> g_stage_lines{};

bool not_written(std::string_view key) noexcept {
  for (const std::string_view k : kNotWritten) {
    if (k == key)
      return true;
  }
  return false;
}

class LoadVisitor final : public SettingsVisitor {
 public:
  constexpr explicit LoadVisitor(std::string_view text) noexcept : text_(text) {}

  bool is_loading() const noexcept override { return true; }

  // Lines end at '\n' or '\r'; "key=" must start the line, as written.
  std::optional<std::string_view> read(std::string_view key) const noexcept override {
    std::optional<std::string_view> found;
    usize i = 0;
    while (i < text_.size()) {
      usize end = i;
      while (end < text_.size() && text_[end] != '\n' && text_[end] != '\r')
        ++end;
      const std::string_view line = sv_slice(text_, i, end - i);
      if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == '=')
        found = sv_slice(line, key.size() + 1);
      i = end + 1;
    }
    return found;
  }

  void write(std::string_view, std::string_view) noexcept override {}

 private:
  std::string_view text_;
};

class SaveVisitor final : public SettingsVisitor {
 public:
  SaveVisitor() noexcept {
    g_stage_lines.clear();
    g_stage_len = 0;
  }

  bool is_loading() const noexcept override { return false; }
  std::optional<std::string_view> read(std::string_view) const noexcept override { return {}; }

  void write(std::string_view key, std::string_view value) noexcept override {
    const usize n = key.size() + 1 + value.size() + 1;
    if (g_stage_len + n > g_stage.size() || g_stage_lines.full())
      return;
    StagedLine line{.off = static_cast<u16>(g_stage_len), .key_len = static_cast<u16>(key.size()),
                    .len = static_cast<u16>(n)};
    char* at = std::copy(key.begin(), key.end(), g_stage.data() + g_stage_len);
    *at++ = '=';
    at = std::copy(value.begin(), value.end(), at);
    *at = '\n';
    g_stage_len += n;
    (void)g_stage_lines.push_back(line);
  }

  // The file's text, in kFileOrder, cut to kTextMax - 1 bytes.
  usize emit(std::span<char> out) noexcept {
    StringSink sink(out);
    for (const std::string_view k : kFileOrder) {
      if (k == kWatchLabelKey) {
        for (const CommandMeta& meta : kCommandMeta)
          emit_matching(sink, [&](std::string_view key) noexcept { return key == meta.key; });
        emit_matching(sink, [](std::string_view key) noexcept {
          return key.starts_with(kWatchLabelKey);
        });
      } else if (k.empty()) {
        emit_matching(sink, [](std::string_view key) noexcept { return !not_written(key); });
      } else {
        emit_matching(sink, [&](std::string_view key) noexcept { return key == k; });
      }
    }
    return sink.size();
  }

 private:
  template <typename Match>
  void emit_matching(StringSink& sink, Match&& match) noexcept {
    for (StagedLine& line : g_stage_lines) {
      const std::string_view key(g_stage.data() + line.off, line.key_len);
      if (line.emitted || !match(key))
        continue;
      line.emitted = true;
      sink.cat(std::string_view(g_stage.data() + line.off, line.len));
    }
  }
};

i32 menu_size_of(i32 scale) noexcept {
  return (scale == 32 || scale == 2) ? 1 : scale == 40 ? 2 : (scale == 48 || scale == 3) ? 3 : 0;
}

// What load_settings needs after visiting (only read).
struct LoadExtras {
  i32 frame_advance_button = 0;
};

void visit_core(SettingsVisitor& v, LoadExtras& extras) noexcept {
  auto& cs = g_core_settings;
  if (v.is_loading()) {
    v.visit("settings_version", cs.settings_version);
    v.visit("frame_advance_button", extras.frame_advance_button);
    if (auto code = v.read("language"))
      cs.lang_index = lang_index_of(sv_slice(*code, 0, 7));
    i32 size = -1;
    v.visit("menu_size", size, 0, static_cast<i32>(kMenuScales.size()) - 1);
    if (size >= 0)
      cs.menu_scale = kMenuScales[static_cast<usize>(size)];
    v.visit("menu_position", cs.menu_position, 0, static_cast<usize>(gz::render::MenuPosition::COUNT));
    i32 opacity = -1;
    v.visit("opacity", opacity, 0, 100);
    if (opacity >= 0)
      cs.menu_opacity = opacity / 10 * 10;
  } else {
    i32 version = kSettingsVersion;
    v.visit("settings_version", version);
    const bool known = cs.lang_index >= 0 && static_cast<usize>(cs.lang_index) < kLangCodes.size();
    v.write("language", kLangCodes[known ? static_cast<usize>(cs.lang_index) : 0]);
    i32 size = menu_size_of(cs.menu_scale);
    v.visit("menu_size", size);
    v.visit("menu_position", cs.menu_position, 0, static_cast<usize>(gz::render::MenuPosition::COUNT));
    v.visit("opacity", cs.menu_opacity);
    v.write("menu_style", "0");  // the game's style, the only one
  }
  v.visit("frame_advance", cs.frame_advance);
  v.visit("frame_advance_in_pause", cs.frame_advance_in_pause);
  v.visit("pause_display", cs.pause_display);
  v.visit("remote_control", cs.remote_control);
  v.visit("system_keyboard", cs.system_keyboard);
  v.visit("hide_in_game_menus", cs.hide_in_game_menus);
  v.visit("hide_over_item_wheel", cs.hide_over_item_wheel);
  v.visit("hide_world_over_item_wheel", cs.hide_world_over_item_wheel);
  v.visit("watches_while_exploring", cs.watches_while_exploring);
  v.visit("input_display_while_exploring", cs.input_display_while_exploring);
  v.visit("watches_header", cs.watch_box_header);
  for (const CommandMeta& meta : kCommandMeta) {
    u32 b = binds().bind(meta.id);
    v.visit_bind(meta.key, b);
    if (v.is_loading())
      binds().set_bind(meta.id, b);
  }
}

void visit_all_settings(SettingsVisitor& v, LoadExtras& extras) noexcept {
  visit_core(v, extras);
  for_each_feature([&](Feature& f) { f.on_settings(v); });
}

// The settings as they are now, as lines in g_stage.
void stage_settings(SaveVisitor& sv) noexcept {
  LoadExtras unused;
  visit_all_settings(sv, unused);
}

bool stage_differs_from_saved() noexcept {
  return g_stage_len != g_saved_len ||
         !std::equal(g_stage.data(), g_stage.data() + g_stage_len, g_saved.data());
}

void remember_saved() noexcept {
  std::copy_n(g_stage.data(), g_stage_len, g_saved.data());
  g_saved_len = g_stage_len;
  for (const CommandMeta& meta : kCommandMeta)
    g_saved_binds[std::to_underlying(meta.id)] = binds().bind(meta.id);
}

bool binds_changed() noexcept {
  for (const CommandMeta& meta : kCommandMeta) {
    if (g_saved_binds[std::to_underlying(meta.id)] != binds().bind(meta.id))
      return true;
  }
  return false;
}

void write_file(platform::IFileSystem& fs, std::string_view text) noexcept {
  (void)fs.create_dir(kSettingsDir);  // fails harmlessly if it exists
  (void)fs.delete_file(kSettingsPath);
  auto file = fs.create_file(kSettingsPath, static_cast<i64>(text.size()))
                  .and_then([&]() noexcept {
                    return fs.open_scoped_file(kSettingsPath, platform::OpenMode::Write);
                  });
  if (!file.has_value()) {
    platform::log_printf("settings: couldn't write %.*s", static_cast<int>(kSettingsPath.size()),
                         kSettingsPath.data());
    return;
  }
  const bool ok = file->write_at(0, bytes_of(text.data(), text.size()), true).has_value();
  platform::log_printf("%s", ok ? "settings: saved" : "settings: write failed");
}

// Saves the settings if they differ from what the file holds (written or not, they are then what it
// is taken to hold: a failed write isn't retried until something changes).
Result<void, platform::FsError> save_if_changed(platform::IFileSystem& fs) noexcept {
  SaveVisitor sv;
  stage_settings(sv);
  if (!g_force_save && !stage_differs_from_saved())
    return {};
  g_force_save = false;
  write_file(fs, {g_text.data(), sv.emit(g_text)});
  remember_saved();
  g_frames_since_save = 0;
  return {};
}

// Reads the settings file (or the one in the old folder) into g_text. *from is the file read (empty
// if none), *old whether it was the old folder's.
usize read_settings_text(platform::IFileSystem& fs, std::string_view& from, bool& old) noexcept {
  from = {};
  old = false;
  auto file = fs.open_scoped_file(kSettingsPath, platform::OpenMode::Read);
  if (file.has_value()) {
    from = kSettingsPath;
  } else {
    file = fs.open_scoped_file(kLegacySettingsPath, platform::OpenMode::Read);
    if (!file.has_value())
      return 0;
    from = kLegacySettingsPath;
    old = true;
  }
  const i64 size = std::clamp(file->size().value_or(0), i64{0}, static_cast<i64>(kTextMax - 1));
  return file->read_at(0, bytes_of(g_text.data(), static_cast<usize>(size))).value_or(0);
}

}  // namespace

i64 settings_int(std::string_view text) noexcept {
  i64 value = 0;
  usize i = 0;
  const bool negative = !text.empty() && text[0] == '-';
  if (negative)
    ++i;
  for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
    if (value < std::numeric_limits<i64>::max() / 100)  // a longer number stops growing
      value = value * 10 + (text[i] - '0');
  }
  return negative ? -value : value;
}

void SettingsVisitor::visit(std::string_view key, bool& value) noexcept {
  if (is_loading()) {
    if (auto v = read(key))
      value = settings_int(*v) != 0;
  } else {
    write(key, value ? "1" : "0");
  }
}

void SettingsVisitor::visit(std::string_view key, i32& value, i32 min, i32 max) noexcept {
  if (is_loading()) {
    if (auto v = read(key)) {
      const auto parsed = static_cast<i32>(settings_int(*v));
      if (parsed >= min && parsed <= max)
        value = parsed;
    }
  } else {
    FixedString<16> text;
    text.cat(value);
    write(key, text.view());
  }
}

void SettingsVisitor::visit(std::string_view key, u32& value) noexcept {
  if (is_loading()) {
    if (auto v = read(key))
      value = static_cast<u32>(settings_int(*v));
  } else {
    FixedString<16> text;
    text.cat(value);
    write(key, text.view());
  }
}

void SettingsVisitor::visit_bind(std::string_view key, u32& bind_value) noexcept {
  if (is_loading()) {
    if (auto v = read(key)) {
      if (auto parsed = parse_bind(*v))
        bind_value = *parsed;
    }
  } else {
    // "unbound" in English whatever the language: read back by parse_bind
    write(key, format_bind(bind_value, false).view());
  }
}

CoreSettings& core_settings() noexcept { return g_core_settings; }

Result<void, platform::FsError> load_settings(platform::IFileSystem& fs) noexcept {
  if (!fs.mount()) {
    platform::log_printf("settings: no SD card access; settings won't be kept");
    render::post_notice("sloperinaGZ: no SD card access, settings won't be kept");
    return Err(platform::FsError::NotMounted);
  }
  g_mounted = true;
  (void)fs.create_dir(kSettingsDir);
  (void)fs.delete_file(kLogFilePath);  // a fresh one each time the game starts
  (void)fs.create_file(kLogFilePath, 0);
  lang_scan(fs);  // the language files on the SD card, for the language setting

  auto& cs = g_core_settings;
  std::string_view from;
  bool old = false;
  const usize got = read_settings_text(fs, from, old);
  cs.settings_version = 0;  // a file without one is from before 1
  LoadExtras extras;
  LoadVisitor lv({g_text.data(), got});
  visit_all_settings(lv, extras);

  const CommandMeta& advance = kCommandMeta[std::to_underlying(Command::FrameAdvance)];
  const bool advance_bind_read = lv.read(advance.key).and_then([](std::string_view b) noexcept {
    return parse_bind(b);
  }).has_value();
  // a file from before frame advance was off by default: off, once (saved below with the version)
  const i32 file_version = cs.settings_version;
  const bool updated = got && file_version < kSettingsVersion;
  if (got && file_version < 1)
    cs.frame_advance = false;
  if (got && file_version < 2 && bind_length(binds().bind(Command::Freecam)) == 0)
    binds().set_bind(Command::Freecam, kCommandMeta[std::to_underlying(Command::Freecam)].default_bind);
  auto migrate_default = [](Command cmd, u32 old_bind) noexcept {
    if (binds().bind(cmd) == old_bind)
      binds().set_bind(cmd, kCommandMeta[std::to_underlying(cmd)].default_bind);
  };
  if (got && file_version == 5) {
    constexpr std::array previous_hss_binds = {
        std::pair{Command::HssPushForward, pack_bind(btn_idx::R, btn_idx::ZL, btn_idx::DUp)},
        std::pair{Command::HssPushBackward, pack_bind(btn_idx::R, btn_idx::ZL, btn_idx::DDown)},
        std::pair{Command::HssPushLeft, pack_bind(btn_idx::R, btn_idx::ZL, btn_idx::DLeft)},
        std::pair{Command::HssPushRight, pack_bind(btn_idx::R, btn_idx::ZL, btn_idx::DRight)},
        std::pair{Command::HssDecreaseStep, pack_bind(btn_idx::R, btn_idx::ZR, btn_idx::DLeft)},
        std::pair{Command::HssIncreaseStep, pack_bind(btn_idx::R, btn_idx::ZR, btn_idx::DRight)},
        std::pair{Command::HssCreatePointHere, pack_bind(btn_idx::R, btn_idx::ZR, btn_idx::DUp)},
        std::pair{Command::HssSetPointAtLink, pack_bind(btn_idx::R, btn_idx::ZR, btn_idx::DDown)},
    };
    for (const auto& [cmd, old_bind] : previous_hss_binds)
      migrate_default(cmd, old_bind);
  } else if (got && file_version < 5) {
    const bool used_r3 = file_version == 3;
    if (used_r3)
      migrate_default(Command::Ragdoll, kBindNone);
    migrate_default(Command::HssPushForward, used_r3 ? pack_bind(btn_idx::R3, btn_idx::DUp)
        : pack_bind(btn_idx::R, btn_idx::A, btn_idx::X, btn_idx::DUp));
    migrate_default(Command::HssDecreaseStep, used_r3 ? pack_bind(btn_idx::R3, btn_idx::DLeft)
        : pack_bind(btn_idx::R, btn_idx::X, btn_idx::A, btn_idx::DLeft));
    migrate_default(Command::HssIncreaseStep, used_r3 ? pack_bind(btn_idx::R3, btn_idx::DRight)
        : pack_bind(btn_idx::R, btn_idx::X, btn_idx::A, btn_idx::DRight));
    migrate_default(Command::HssCreatePointHere, used_r3 ? pack_bind(btn_idx::R3, btn_idx::DDown)
        : pack_bind(btn_idx::R, btn_idx::X, btn_idx::A, btn_idx::DDown));
  }
  // frame advance on R, from before the binds: its binds, R and R + L3 (saved in the new form below)
  const bool fa_on_r = !advance_bind_read && extras.frame_advance_button == 1;
  if (fa_on_r) {
    binds().set_bind(Command::FrameAdvance, parse_bind("R").value_or(kBindNone));
    binds().set_bind(Command::FrameRun, parse_bind("R + L3").value_or(kBindNone));
  }
  for (const CommandMeta& meta : kCommandMeta) {  // a needed one left unbound (by hand): its default
    if (meta.required && bind_length(binds().bind(meta.id)) == 0)
      binds().set_bind(meta.id, meta.default_bind);
  }
  if (!got)
    cs.settings_version = kSettingsVersion;

  {
    SaveVisitor sv;
    stage_settings(sv);
    remember_saved();
  }
  g_frames_since_save = 0;
  if (got)
    platform::log_printf("settings: loaded %.*s", static_cast<int>(from.size()), from.data());
  else
    platform::log_printf("settings: none yet (%.*s)", static_cast<int>(kSettingsPath.size()),
                         kSettingsPath.data());
  if (updated)
    platform::log_printf("settings: updated from version %d to %d", static_cast<int>(file_version),
                         static_cast<int>(kSettingsVersion));
  if (fa_on_r)
    platform::log_printf(
        "settings: frame advance on R (frame_advance_button=1): bind_advance=R, bind_run=R + L3");
  // differs from now: written (to the new folder) at the next chance
  g_force_save = old || updated || fa_on_r;
  return {};
}

Result<void, platform::FsError> save_settings(platform::IFileSystem& fs) noexcept {
  if (!g_mounted)
    return Err(platform::FsError::NotMounted);
  return save_if_changed(fs);
}

void settings_frame(platform::IFileSystem& fs, bool menu_open) noexcept {
  if (!g_mounted)
    return;
  ++g_frames_since_save;
  if ((menu_open && !binds_changed()) || g_frames_since_save < kSaveGapFrames)
    return;
  (void)save_if_changed(fs);
}

void settings_log_frame(platform::IFileSystem& fs) noexcept {
  if (!g_mounted || ++g_frames_since_log < kLogGapFrames)
    return;
  g_frames_since_log = 0;
  const usize n = platform::log_take_pending(g_log_chunk);
  if (n == 0)
    return;
  constexpr auto kAppend = platform::OpenMode::Write | platform::OpenMode::AllowAppend;
  auto file = fs.open_scoped_file(kLogFilePath, kAppend);
  if (!file.has_value()) {
    (void)fs.create_file(kLogFilePath, 0);
    file = fs.open_scoped_file(kLogFilePath, kAppend);
    if (!file.has_value())
      return;
  }
  const i64 size = file->size().value_or(0);
  (void)file->write_at(size, bytes_of(std::as_const(g_log_chunk).data(), n), true);
}

}  // namespace gz::app
