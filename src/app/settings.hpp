#pragma once

#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "core/string.hpp"
#include "core/types.hpp"
#include "platform/fs.hpp"
#include "render/ui_frame.hpp"

namespace gz::app {

// settings.ini: one "key=value" per line, the last line of
// a key wins, unknown keys are ignored (and dropped on the next save). Numbers are decimal, read up
// to the first non-digit ("20.5" is 20, "x" is 0); a value out of its range leaves the setting as it
// was. Features declare their keys once in on_settings() and get both loading and saving.
class SettingsVisitor {
 protected:
  ~SettingsVisitor() = default;

 public:
  virtual bool is_loading() const noexcept = 0;
  // Loading: the value of the file's last "key=" line, if it has one. Saving: nothing.
  virtual std::optional<std::string_view> read(std::string_view key) const noexcept = 0;
  // Saving: writes "key=value". Loading: nothing.
  virtual void write(std::string_view key, std::string_view value) noexcept = 0;

  // 0|1; any non-zero number is on.
  void visit(std::string_view key, bool& value) noexcept;
  void visit(std::string_view key, i32& value, i32 min = std::numeric_limits<i32>::min(),
             i32 max = std::numeric_limits<i32>::max()) noexcept;
  // Bit masks, written in decimal.
  void visit(std::string_view key, u32& value) noexcept;

  template <typename Enum>
    requires std::is_enum_v<Enum>
  void visit(std::string_view key, Enum& value, i32 min, i32 max) noexcept {
    i32 raw = static_cast<i32>(std::to_underlying(value));
    visit(key, raw, min, max);
    if (is_loading())
      value = static_cast<Enum>(raw);
  }

  // A bind ("R + d-up", "unbound"); one that doesn't parse leaves the bind as it was.
  void visit_bind(std::string_view key, u32& bind_value) noexcept;

  template <usize N>
  void visit_string(std::string_view key, FixedString<N>& value) noexcept {
    if (is_loading()) {
      if (auto v = read(key))
        value.assign(*v);
    } else {
      write(key, value.view());
    }
  }
  // A value longer than most (watch_list).
  void visit_long_string(std::string_view key, FixedString<320>& value) noexcept { visit_string(key, value); }
};

// A number as settings.ini's reader takes it: an optional '-', then digits up to the first
// non-digit (none: 0).
i64 settings_int(std::string_view text) noexcept;

struct CoreSettings {
  i32 menu_scale = 0;  // 0 = auto, 32 = small (2x), 40 = medium (2.5x), 48 = large (3x)
  render::MenuPosition menu_position = render::MenuPosition::TopLeft;
  i32 menu_opacity = 100;  // 0..100, in tens
  i32 lang_index = 0;      // into kLangCodes
  i32 settings_version = 2;  // what the file read was written for (0: before versions)
  bool frame_advance = false;
  bool frame_advance_in_pause = false;
  bool pause_display = true;
  bool remote_control = false;
  bool system_keyboard = true;
  bool hide_in_game_menus = true;
  bool hide_over_item_wheel = false;
  bool hide_world_over_item_wheel = true;
  bool watches_while_exploring = false;
  bool input_display_while_exploring = false;
  bool watch_box_header = true;
};

CoreSettings& core_settings() noexcept;

inline constexpr std::string_view kSettingsDir = platform::kSdDir;
inline constexpr std::string_view kSettingsPath = platform::sd_path<"settings.ini">();
inline constexpr std::string_view kLegacySettingsPath = "ootgz:/ootgz/settings.ini";
inline constexpr std::string_view kLogFilePath = platform::sd_path<"log.txt">();

// First frame: mounts the SD card (once; without it nothing is kept and a notice says so), makes the
// folder, starts a fresh log.txt, finds the language files and reads settings.ini (or the old
// folder's), updating a file from an older version.
Result<void, platform::FsError> load_settings(platform::IFileSystem& fs) noexcept;
// Writes settings.ini now if the settings differ from what it holds.
Result<void, platform::FsError> save_settings(platform::IFileSystem& fs) noexcept;
// Every frame: every 2 s at most, saves what changed, with the menu closed (a changed bind also with
// the menu open: the game may be quit with it open).
void settings_frame(platform::IFileSystem& fs, bool menu_open) noexcept;

// Every frame: about once a second, appends what was logged to log.txt.
void settings_log_frame(platform::IFileSystem& fs) noexcept;

}  // namespace gz::app
