#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>

#include "app/feature.hpp"
#include "core/containers.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "platform/fs.hpp"

namespace gz::features {

inline constexpr std::string_view kMarkersPath = platform::sd_path<"markers.txt">();
inline constexpr usize kMarkersMax = 16;
inline constexpr usize kMarkerNameMax = 20;
inline constexpr usize kMarkerMapMax = 39;

// All-zero by default (hidden, not shown), so the marker list stays in .bss.
struct Marker {
  bool hidden = false;
  Vec3 pos{};
  FixedString<64> map{};
  FixedString<32> name{};
};

// markers.txt's text: the markers in its lines, at most out.size(); lines that aren't one are left
// out. Its lines: <shown 0|1>, <x>, <y>, <z>, <map>, <name> (the name to the end of the line, the
// map and name both optional); blank lines and lines starting '#' are skipped.
usize markers_parse(std::string_view text, std::span<Marker> out) noexcept;
// The file's text for `list` in `buf` (cut to fit, NUL-terminated); returns its length.
usize markers_format(std::span<const Marker> list, std::span<char> buf) noexcept;

// Where a marker is taken from.
enum class MarkSource : u8 { Hook, Freecam, Browser };

// debug > mark coordinates: magenta rings, each with a beam, at coordinates marked from the
// hookshot's hook, the free camera or the actor browser. Each is drawn at its coordinates in every
// map and keeps the map it was marked in. The list is kept in markers.txt on the SD card, written
// 30 frames after the last change.
class MarkersFeature final : public app::Feature {
 public:
  constexpr MarkersFeature() noexcept = default;

  std::string_view name() const noexcept override { return "markers"; }
  void on_frame(bool menu_open) noexcept override;
  void on_overlay(render::Overlay3D& ov) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;
  void on_settings(app::SettingsVisitor& v) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_markers(std::string_view args, StringSink& out) noexcept;

  // A shown marker where `source` is now; false, with a notice, if there is nothing to mark there
  // or the list is full.
  bool mark(MarkSource source) noexcept;
  bool add_marker(Vec3 pos, std::string_view map, std::string_view label,
                  bool shown = true) noexcept;
  void remove(usize i) noexcept;
  void set_shown(usize i, bool shown) noexcept;
  void rename(usize i, std::string_view name) noexcept;
  void set_axis(usize i, usize axis, f32 value) noexcept;
  // Link to marker `i`'s coordinates in this map; false, with a notice, if he can't be moved now.
  bool goto_marker(usize i) noexcept;
  // Reads the file again, replacing the list; false (the list kept) if it can't be read.
  bool reload() noexcept;
  void clear() noexcept;

  // Lines of: <0|1>, <x>, <y>, <z>, <map>, <name>; blank lines and lines starting '#' skipped.
  bool save_file(platform::IFileSystem& fs) const noexcept;
  bool load_file(platform::IFileSystem& fs) noexcept;

  bool show_markers = true;
  bool show_beams = true;

 private:
  struct Columns {
    i32 name;
    std::array<i32, 3> coord;
    i32 map;
    std::array<i32, 5> at;  // where name, x, y, z, map start
  };

  void changed() noexcept { ++version_; frames_since_change_ = 0; }
  Columns columns() const noexcept;
  void format_line(i32 i, StringSink& out) const noexcept;
  i32 selected_marker() const noexcept;
  bool marker_cursor(i16& start, i16& len) const noexcept;
  void set_part(int dir) noexcept;
  void show_part_hints() noexcept;
  void sync_part() noexcept;
  void press(usize i) noexcept;
  void open_edit(usize i) noexcept;
  void move_axis(usize axis, int steps) noexcept;
  std::optional<usize> active_hss_marker() const noexcept;
  void format_hss_marker(StringSink& out) const noexcept;
  void step_hss_marker(int dir) noexcept;
  void activate_hss_marker() noexcept;
  void rebuild_list_page() noexcept;
  void build_edit_page() noexcept;

  u16 list_page_id_ = 0xFFFFu;
  u16 edit_page_id_ = 0xFFFFu;
  usize first_row_ = 0;
  i32 part_ = 0;
  usize last_cursor_ = 0;  // the list page's cursor when sync_part last looked
  i32 armed_ = -1;
  usize editing_ = 0;
  usize hss_marker_ = 0;
  i32 step_ = 2;
  u32 version_ = 0;
  u32 saved_version_ = 0;
  u32 built_version_ = 0;
  u32 frames_since_change_ = 0;
  bool loaded_ = false;
};

extern constinit MarkersFeature g_markers;
inline MarkersFeature& markers_feature() noexcept { return g_markers; }

}  // namespace gz::features
