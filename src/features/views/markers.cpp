#include "core/binary.hpp"
#include "features/views/markers.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>

#include "app/lang.hpp"
#include "app/remote_args.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/menu.hpp"
#include "app/ui/osk.hpp"
#include "features/debug/freecam.hpp"
#include "features/debug/placer.hpp"
#include "features/link/hsstore.hpp"
#include "features/link/position.hpp"
#include "game/actors.hpp"
#include "game/camera.hpp"
#include "game/gamedata.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"
#include "render/overlay3d.hpp"

namespace gz::features {

namespace {

// Kept outside MarkersFeature (which has a vptr, so lives in .data) so they stay in .bss.
constinit FixedVec<Marker, kMarkersMax> g_list{};
constinit FixedString<32> g_edit_title{};
constinit usize g_edit_shown = 0;  // the marker its page shows
// markers.txt is read and written through this (at most kMarkersMax lines of ~110 bytes).
constinit std::array<char, 4096> g_io{};

constexpr u32 kSaveGapFrames = 30;

constexpr u32 kColour = 0xFFFF00FFu;  // magenta
constexpr u32 kRingSegs = 24;
constexpr f32 kRingRadius = 0.5f;
constexpr f32 kRingLift = 0.03f;
constexpr f32 kBeamHeight = 6.0f;
constexpr f32 kBeamWidth = 0.04f;
// The beam's three edges, at 0, 120 and 240 degrees round the marker.
constexpr std::array<Vec2, 3> kBeamEdges = {
    Vec2{0.0f, 1.0f}, Vec2{0.8660254f, -0.5f}, Vec2{-0.8660254f, -0.5f}};

// Row columns: the delete cross, the shown box, then name, x, y, z and map.
constexpr i32 kColShow = 2;
constexpr i32 kColName = 5;
constexpr i32 kNameMax = 12;
constexpr i32 kGapNum = 1;
constexpr i32 kGapText = 2;
constexpr i32 kLineMax = 60;
constexpr u8 kCheckOff = 0x01;  // gz's checkbox, two cells
constexpr u8 kCheckOn = 0x02;
constexpr char kWideRest = '\x03';  // the second cell of a two-cell icon

enum Part : i32 { kRemove, kShow, kName, kEdit, kParts };

constexpr std::array<std::string_view, kParts> kPartHints = {{
    "L: delete the marker (L again to be sure)",
    "L: show or hide it",
    "L: rename it",
    "L: edit its x, y, z, or take Link to it",
}};

constexpr std::array<std::string_view, 3> kSourceWords = {{"hook", "camera", "browser"}};

constexpr std::array<std::string_view, 4> kStepLabels = {{"0.01", "0.1", "1", "10"}};
constexpr std::array<f64, 4> kStepVals = {{0.01, 0.1, 1.0, 10.0}};

constexpr std::array<std::string_view, 3> kAxisLabels = {{"x", "y", "z"}};
constexpr std::array<std::string_view, 3> kAxisHints = {{
    "d-left/right: move the marker along x by the step (L held: ten steps)",
    "d-left/right: move the marker up or down by the step (L held: ten steps)",
    "d-left/right: move the marker along z by the step (L held: ten steps)",
}};

f32 axis_of(const Vec3& v, usize axis) noexcept {
  return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

f32& axis_of(Vec3& v, usize axis) noexcept {
  return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

// A marker editor's x, y or z as shown: the coordinate, in metres.
template <usize Axis>
void axis_text(i32 /*steps*/, StringSink& out) noexcept {
  if (g_edit_shown >= g_list.size()) {
    out.cat("-");
    return;
  }
  std::array<char, 24> v{};
  const int n = std::snprintf(v.data(), v.size(), "%.2f",
                              static_cast<double>(axis_of(g_list[g_edit_shown].pos, Axis)));
  if (n > 0)
    out.append({v.data(), static_cast<usize>(n) < v.size() ? static_cast<usize>(n) : v.size() - 1});
}
constexpr std::array<void (*)(i32, StringSink&) noexcept, 3> kAxisText = {
    axis_text<0>, axis_text<1>, axis_text<2>};

// Writes `text` into `line` from column `at`, cut to `width`.
void put_col(std::span<char> line, i32 at, i32 width, std::string_view text) noexcept {
  for (i32 i = 0; i < width && static_cast<usize>(i) < text.size(); ++i) {
    const usize at_i = static_cast<usize>(at + i);
    if (at_i < line.size())
      line[at_i] = text[static_cast<usize>(i)];
  }
}

std::string_view map_text(const Marker& m) noexcept {
  return m.map.empty() ? std::string_view{"?"} : m.map.view();
}

// --- markers.txt -------------------------------------------------------------------------------

bool is_blank(char c) noexcept { return c == ' ' || c == '\t'; }

void skip_spaces(std::string_view& p) noexcept {
  while (!p.empty() && is_blank(p.front()))
    p.remove_prefix(1);
}

// A decimal number ("-12.5", "3", ".25"); false if there are no digits.
bool parse_number(std::string_view& pp, f32& out) noexcept {
  std::string_view p = pp;
  skip_spaces(p);
  const bool negative = !p.empty() && p.front() == '-';
  if (!p.empty() && (p.front() == '-' || p.front() == '+'))
    p.remove_prefix(1);
  f64 value = 0.0;
  f64 scale = 1.0;
  bool digits = false;
  for (; !p.empty() && p.front() >= '0' && p.front() <= '9'; p.remove_prefix(1), digits = true)
    value = value * 10.0 + (p.front() - '0');
  if (!p.empty() && p.front() == '.')
    for (p.remove_prefix(1); !p.empty() && p.front() >= '0' && p.front() <= '9';
         p.remove_prefix(1), digits = true)
      value += (p.front() - '0') * (scale /= 10.0);
  if (!digits)
    return false;
  out = static_cast<f32>(negative ? -value : value);
  pp = p;
  return true;
}

// Past the comma ending a field (spaces before it allowed); false if there isn't one.
bool next_field(std::string_view& pp) noexcept {
  std::string_view p = pp;
  skip_spaces(p);
  if (p.empty() || p.front() != ',')
    return false;
  p.remove_prefix(1);
  skip_spaces(p);
  pp = p;
  return true;
}

// Text up to the end of the field (a comma, if `to_comma`) or of the line, its spaces trimmed.
template <usize N>
void copy_field(std::string_view& p, FixedString<N>& out, usize max, bool to_comma) noexcept {
  usize end = 0;
  while (end < p.size() && p[end] != '\n' && p[end] != '\r' && !(to_comma && p[end] == ','))
    ++end;
  usize last = end;
  while (last > 0 && is_blank(p[last - 1]))
    --last;
  out.assign(sv_slice(p, 0, std::min(last, max)));
  p.remove_prefix(end);
}

bool parse_line(std::string_view p, Marker& m) noexcept {
  m = Marker{};
  skip_spaces(p);
  if (p.empty() || (p.front() != '0' && p.front() != '1'))
    return false;
  m.hidden = p.front() != '1';
  p.remove_prefix(1);
  for (usize k = 0; k < 3; ++k) {
    f32 v = 0.0f;
    if (!next_field(p) || !parse_number(p, v))
      return false;
    axis_of(m.pos, k) = v;
  }
  if (!next_field(p))
    return false;
  copy_field(p, m.map, kMarkerMapMax, true);
  if (!p.empty() && p.front() == ',') {
    p.remove_prefix(1);
    skip_spaces(p);
    copy_field(p, m.name, kMarkerNameMax, false);
  }
  return true;
}

// A field written back: no line breaks, and the map no commas (they'd end it).
template <usize N>
FixedString<N> clean(std::string_view in, bool commas) noexcept {
  FixedString<N> out{};
  for (const char c : in)
    out.push_back(c == '\n' || c == '\r' || (!commas && c == ',') ? ' ' : c);
  return out;
}

}  // namespace

usize markers_parse(std::string_view text, std::span<Marker> out) noexcept {
  usize n = 0;
  while (!text.empty() && n < out.size()) {
    std::string_view p = text;
    skip_spaces(p);
    if (!p.empty() && p.front() != '#' && p.front() != '\n' && p.front() != '\r' &&
        parse_line(p, out[n]))
      ++n;
    const usize nl = text.find('\n');
    text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
  }
  return n;
}

usize markers_format(std::span<const Marker> list, std::span<char> buf) noexcept {
  if (buf.empty())
    return 0;
  const usize len = buf.size();
  int at = std::snprintf(buf.data(), len,
                         "# sloperinaGZ markers (debug > mark coordinates), one a line:\n"
                         "# <shown 0|1>, <x>, <y>, <z>, <map it was marked in>, <name>\n");
  for (const Marker& m : list) {
    if (at < 0 || static_cast<usize>(at) >= len)
      break;
    const auto map = clean<kMarkerMapMax + 1>(m.map.view(), false);
    const auto name = clean<kMarkerNameMax + 1>(m.name.view(), true);
    at += std::snprintf(buf.data() + at, len - static_cast<usize>(at), "%d, %.2f, %.2f, %.2f, %s, %s\n",
                        m.hidden ? 0 : 1, static_cast<double>(m.pos.x), static_cast<double>(m.pos.y),
                        static_cast<double>(m.pos.z), map.c_str(), name.c_str());
  }
  if (at < 0)
    return 0;
  return static_cast<usize>(at) < len ? static_cast<usize>(at) : len - 1;
}

constinit MarkersFeature g_markers{};

// --- the list -----------------------------------------------------------------------------------

void MarkersFeature::clear() noexcept {
  g_list.clear();
  changed();
}

bool MarkersFeature::add_marker(Vec3 pos, std::string_view map, std::string_view label,
                                bool shown) noexcept {
  if (g_list.full())
    return false;
  Marker m{};
  m.hidden = !shown;
  m.pos = pos;
  m.map.assign(sv_slice(map, 0, kMarkerMapMax));
  m.name.assign(sv_slice(label, 0, kMarkerNameMax));
  if (!g_list.push_back(m))
    return false;
  changed();
  return true;
}

bool MarkersFeature::mark(MarkSource source) noexcept {
  if (g_list.full()) {
    render::post_notice("the markers are full: delete one first");
    return false;
  }
  std::optional<Vec3> pos;
  FixedString<48> name{};
  switch (source) {
    case MarkSource::Hook:
      pos = hsstore_feature().hook_pos();
      if (!pos)
        render::post_notice("no hookshot hook to mark: fire the hookshot first");
      break;
    case MarkSource::Freecam:
      if (placer_feature().mode == PlacerMode::Off)
        pos = freecam_feature().eye();
      if (!pos)
        render::post_notice("turn the free camera on first");
      break;
    case MarkSource::Browser: {
      game::ActorInfo a{};
      if (const uptr actor = placer_feature().selected(); actor && game::actor_read(actor, a)) {
        pos = a.pos;
        name.assign(a.name.view());
      } else {
        pos = placer_feature().spot();
      }
      if (!pos)
        render::post_notice("open the actor browser first (debug > actors)");
      break;
    }
  }
  if (!pos)
    return false;
  if (name.empty()) {
    name.cat(kSourceWords[static_cast<usize>(source)], ' ', static_cast<i64>(g_list.size() + 1));
  }
  const auto map = game::current_map();
  if (!add_marker(*pos, map.view(), name.view()))
    return false;
  const Marker& m = g_list[g_list.size() - 1];
  platform::log_printf("markers: %s at %.2f %.2f %.2f in %s", m.name.c_str(),
                       static_cast<double>(m.pos.x), static_cast<double>(m.pos.y),
                       static_cast<double>(m.pos.z), map.empty() ? "?" : map.c_str());
  render::post_noticef("marked %s: %.2f %.2f %.2f", m.name.c_str(), static_cast<double>(m.pos.x),
                       static_cast<double>(m.pos.y), static_cast<double>(m.pos.z));
  return true;
}

void MarkersFeature::remove(usize i) noexcept {
  if (i >= g_list.size())
    return;
  g_list.remove_at(i);
  changed();
}

void MarkersFeature::set_shown(usize i, bool shown) noexcept {
  if (i >= g_list.size() || g_list[i].hidden == !shown)
    return;
  g_list[i].hidden = !shown;
  changed();
}

void MarkersFeature::rename(usize i, std::string_view name) noexcept {
  if (i >= g_list.size() || name.empty())
    return;
  g_list[i].name.assign(sv_slice(name, 0, kMarkerNameMax));
  changed();
}

void MarkersFeature::set_axis(usize i, usize axis, f32 value) noexcept {
  if (i >= g_list.size() || axis > 2 || axis_of(g_list[i].pos, axis) == value)
    return;
  axis_of(g_list[i].pos, axis) = value;
  changed();
}

bool MarkersFeature::goto_marker(usize i) noexcept {
  if (i >= g_list.size())
    return false;
  const Marker& m = g_list[i];
  if (!position_feature().goto_pos(m.pos.x, m.pos.y, m.pos.z))
    return false;
  const auto map = game::current_map();
  platform::log_printf("markers: go to %s at %.2f %.2f %.2f (marked in %.*s, now in %s)",
                       m.name.c_str(), static_cast<double>(m.pos.x), static_cast<double>(m.pos.y),
                       static_cast<double>(m.pos.z), static_cast<int>(map_text(m).size()),
                       map_text(m).data(), map.empty() ? "?" : map.c_str());
  render::post_noticef("go to marker %s", m.name.c_str());
  return true;
}

// --- the file -----------------------------------------------------------------------------------

bool MarkersFeature::save_file(platform::IFileSystem& fs) const noexcept {
  const usize n = markers_format(g_list.span(), g_io);
  (void)fs.create_dir(platform::kSdDir);
  return fs.write_file(kMarkersPath, bytes_of(std::as_const(g_io).data(), n)).has_value();
}

// Reads the first 4095 bytes of the file: the markers in them.
bool MarkersFeature::load_file(platform::IFileSystem& fs) noexcept {
  auto file = fs.open_scoped_file(kMarkersPath, platform::OpenMode::Read);
  if (!file.has_value())
    return false;
  const auto size = file->size();
  if (!size.has_value())
    return false;
  const usize want = std::min(static_cast<usize>(*size < 0 ? 0 : *size), g_io.size() - 1);
  usize got = 0;
  if (want > 0) {
    const auto n = file->read_at(0, bytes_of(g_io.data(), want));
    if (!n.has_value() || *n == 0)
      return false;  // there, but not read: the list kept
    got = *n;
  }
  std::array<Marker, kMarkersMax> read{};
  const usize n = markers_parse({g_io.data(), got}, read);
  g_list.clear();
  for (const Marker& m : std::span(read).first(n))
    (void)g_list.push_back(m);
  ++version_;
  saved_version_ = version_;
  return true;
}

bool MarkersFeature::reload() noexcept {
  if (!load_file(platform::sd_fs())) {
    render::post_notice("no markers file to read (sd:/sloperinaGZ/markers.txt)");
    return false;
  }
  platform::log_printf("markers: read %u from %.*s", static_cast<unsigned>(g_list.size()),
                       static_cast<int>(kMarkersPath.size()), kMarkersPath.data());
  render::post_noticef("read %d markers", static_cast<int>(g_list.size()));
  return true;
}

void MarkersFeature::on_frame(bool /*menu_open*/) noexcept {
  auto& fs = platform::sd_fs();
  if (fs.is_mounted()) {
    if (!loaded_) {
      // The first frame the SD card is there: the file, before anything is written over it.
      loaded_ = true;
      // read: the list is the file's; not read: markers made before the mount are saved later
      if (load_file(fs))
        platform::log_printf("markers: read %u from %.*s", static_cast<unsigned>(g_list.size()),
                             static_cast<int>(kMarkersPath.size()), kMarkersPath.data());
    } else if (version_ != saved_version_ && ++frames_since_change_ >= kSaveGapFrames) {
      if (save_file(fs))
        platform::log_printf("markers: saved %u", static_cast<unsigned>(g_list.size()));
      else
        platform::log_printf("markers: couldn't write %.*s", static_cast<int>(kMarkersPath.size()),
                             kMarkersPath.data());
      saved_version_ = version_;
    }
  }
  if (built_version_ != version_)
    rebuild_list_page();
  if (app::menu_system().current_page() != list_page_id_)
    armed_ = -1;
  else
    sync_part();
}

// --- drawing ------------------------------------------------------------------------------------

void MarkersFeature::on_overlay(render::Overlay3D& ov) noexcept {
  ov.set_source(render::OverlaySource::Markers);
  if (!show_markers)
    return;
  for (const Marker& m : g_list) {
    if (m.hidden)
      continue;
    ov.ring({m.pos.x, m.pos.y + kRingLift, m.pos.z}, kRingRadius, kRingSegs, kColour, false);
    if (!show_beams)
      continue;
    for (const Vec2 e : kBeamEdges) {
      const Vec3 base{m.pos.x + e.x * kBeamWidth, m.pos.y, m.pos.z + e.y * kBeamWidth};
      ov.line(base, base + Vec3{0.0f, kBeamHeight, 0.0f}, kColour, false);
    }
  }
}

void MarkersFeature::on_settings(app::SettingsVisitor& v) noexcept {
  v.visit("markers_shown", show_markers);
  v.visit("marker_beams", show_beams);
}

// --- the menu -----------------------------------------------------------------------------------

// Each column as wide as its longest entry or its heading.
MarkersFeature::Columns MarkersFeature::columns() const noexcept {
  Columns c{};
  c.name = static_cast<i32>(app::tr("name").size());
  c.coord = {1, 1, 1};
  for (usize i = 0; i < g_list.size(); ++i) {
    const i32 n = static_cast<i32>(armed_ == static_cast<i32>(i) ? app::tr("delete?").size()
                                                                 : g_list[i].name.size());
    c.name = std::clamp(n, c.name, kNameMax);
    for (usize k = 0; k < 3; ++k) {
      std::array<char, 24> v{};
      const int w = std::snprintf(v.data(), v.size(), "%.2f",
                                  static_cast<double>(axis_of(g_list[i].pos, k)));
      c.coord[k] = std::max(c.coord[k], w);
    }
  }
  c.at[0] = kColName;
  c.at[1] = c.at[0] + c.name + kGapText;
  c.at[2] = c.at[1] + c.coord[0] + kGapNum;
  c.at[3] = c.at[2] + c.coord[1] + kGapNum;
  c.at[4] = c.at[3] + c.coord[2] + kGapText;
  c.map = std::clamp(kLineMax - c.at[4], 1, static_cast<i32>(kMarkerMapMax));
  return c;
}

// The column headings (i -1) or marker i's row.
void MarkersFeature::format_line(i32 i, StringSink& out) const noexcept {
  if (i >= static_cast<i32>(g_list.size())) {
    out.cat("-");
    return;
  }
  const Columns c = columns();
  // The whole line, its cells from the row's cross on; a marker's row is written after the cross and
  // its space (the row's icon), the heading's has two spaces there to line up.
  std::array<char, 80> buf{};
  const i32 n = std::clamp(c.at[4] + c.map, 0, static_cast<i32>(buf.size()));
  std::span<char> line(buf.data(), static_cast<usize>(n));
  for (char& ch : line)
    ch = ' ';
  std::array<std::array<char, 24>, 3> v{};
  std::string_view name;
  std::string_view map;
  if (i < 0) {
    name = app::tr("name");
    map = app::tr("map");
    for (usize k = 0; k < 3; ++k)
      v[k][0] = "xyz"[k];
  } else {
    const Marker& m = g_list[static_cast<usize>(i)];
    if (line.size() > static_cast<usize>(kColShow) + 1) {
      line[static_cast<usize>(kColShow)] = static_cast<char>(m.hidden ? kCheckOff : kCheckOn);
      line[static_cast<usize>(kColShow) + 1] = kWideRest;
    }
    name = armed_ == i ? app::tr("delete?") : m.name.view();
    map = map_text(m);
    for (usize k = 0; k < 3; ++k)
      (void)std::snprintf(v[k].data(), v[k].size(), "%.2f",
                          static_cast<double>(axis_of(m.pos, k)));
  }
  put_col(line, c.at[0], c.name, name);
  for (usize k = 0; k < 3; ++k)
    put_col(line, c.at[1 + k], c.coord[k], v[k].data());
  put_col(line, c.at[4], c.map, map);
  usize len = line.size();
  while (len > 0 && line[len - 1] == ' ')
    --len;
  const usize from = i < 0 ? 0 : 2;
  if (len > from)
    out.append({buf.data() + from, len - from});
}

i32 MarkersFeature::selected_marker() const noexcept {
  const auto* p = app::menu_system().page(list_page_id_);
  if (!p || p->cursor < first_row_)
    return -1;
  const usize i = p->cursor - first_row_;
  return i < g_list.size() ? static_cast<i32>(i) : -1;
}

bool MarkersFeature::marker_cursor(i16& start, i16& len) const noexcept {
  const i32 i = selected_marker();
  if (i < 0)
    return false;
  const Columns c = columns();
  switch (part_) {
    case kRemove:
      start = 0;
      len = 1;
      return true;
    case kShow:
      start = kColShow;
      len = 2;
      return true;
    case kEdit:
      start = static_cast<i16>(c.at[1]);
      len = static_cast<i16>(c.at[3] + c.coord[2] - c.at[1]);
      return true;
    default: {
      const i32 n = static_cast<i32>(g_list[static_cast<usize>(i)].name.size());
      start = kColName;
      len = static_cast<i16>(std::clamp(n, 1, c.name));
      return true;
    }
  }
}

void MarkersFeature::set_part(int dir) noexcept {
  sync_part();
  const i32 next = part_ + (dir < 0 ? -1 : 1);
  part_ = std::clamp(next, 0, kParts - 1);
  armed_ = -1;
  show_part_hints();
}

void MarkersFeature::show_part_hints() noexcept {
  auto* p = app::menu_system().page(list_page_id_);
  if (!p)
    return;
  for (usize k = first_row_; k < first_row_ + g_list.size() && k < p->items.size(); ++k)
    p->items[k].hint = kPartHints[static_cast<usize>(part_)];
}

// gz's rows of buttons: the cursor coming onto a marker's row from a row that isn't one starts on
// its first button; from another marker's row it stays on the same one.
void MarkersFeature::sync_part() noexcept {
  const auto* p = app::menu_system().page(list_page_id_);
  if (!p || p->cursor == last_cursor_)
    return;
  const auto is_marker_row = [this](usize item) noexcept {
    return item >= first_row_ && item - first_row_ < g_list.size();
  };
  const bool from_marker = is_marker_row(last_cursor_);
  last_cursor_ = p->cursor;
  if (is_marker_row(p->cursor) && !from_marker && part_ != 0) {
    part_ = 0;
    show_part_hints();
  }
}

void MarkersFeature::press(usize i) noexcept {
  sync_part();
  if (i >= g_list.size())
    return;
  if (part_ != kRemove)
    armed_ = -1;
  switch (part_) {
    case kRemove:
      if (armed_ != static_cast<i32>(i)) {
        armed_ = static_cast<i32>(i);
        return;
      }
      armed_ = -1;
      render::post_noticef("deleted marker %s", g_list[i].name.c_str());
      remove(i);
      break;
    case kShow:
      set_shown(i, g_list[i].hidden);
      render::post_noticef("marker %s %s", g_list[i].name.c_str(),
                           g_list[i].hidden ? "hidden" : "shown");
      break;
    case kEdit:
      open_edit(i);
      break;
    default:
      app::ui::open_text_input(
          "marker name", g_list[i].name.view(), kMarkerNameMax,
          app::core_settings().system_keyboard, [this, i]() noexcept {
            const auto txt = app::ui::osk().text();
            if (i >= g_list.size() || txt.empty())
              return;
            render::post_noticef("renamed marker %s to %s", g_list[i].name.c_str(),
                                 FixedString<64>(txt).c_str());
            rename(i, txt);
          });
      break;
  }
}

std::optional<usize> MarkersFeature::active_hss_marker() const noexcept {
  if (hss_marker_ < g_list.size() && !g_list[hss_marker_].hidden)
    return hss_marker_;
  for (usize i = 0; i < g_list.size(); ++i) {
    if (!g_list[i].hidden)
      return i;
  }
  return std::nullopt;
}

void MarkersFeature::format_hss_marker(StringSink& out) const noexcept {
  const auto idx = active_hss_marker();
  out.cat("< ", idx ? g_list[*idx].name.view() : std::string_view{"-"}, " >");
}

void MarkersFeature::step_hss_marker(int dir) noexcept {
  const auto cur = active_hss_marker();
  if (!cur)
    return;
  const usize n = g_list.size();
  usize i = *cur;
  do {
    i = (i + (dir < 0 ? n - 1 : 1)) % n;
  } while (g_list[i].hidden);
  hss_marker_ = i;
}

void MarkersFeature::activate_hss_marker() noexcept {
  const auto idx = active_hss_marker();
  if (!idx) {
    render::post_notice("no active markers");
    return;
  }
  const Marker& m = g_list[*idx];
  const auto res = hsstore_feature().set_storage_at(m.pos);
  if (!res) {
    const std::string_view err = game::hookshot_error_str(res.error());
    platform::log_printf("markers: set hookshot storage at %s failed: %.*s", m.name.c_str(),
                         static_cast<int>(err.size()), err.data());
    render::post_noticef("hookshot storage failed: %.*s", static_cast<int>(err.size()), err.data());
    return;
  }
  render::post_noticef("hookshot storage set: %s", m.name.c_str());
  app::menu_system().set_open(false);
}

void MarkersFeature::rebuild_list_page() noexcept {
  built_version_ = version_;
  if (list_page_id_ == app::MenuBuilder::kNoPage)
    return;
  app::menu_system().rebuild_page(list_page_id_, [this](app::MenuBuilder& b) noexcept {
    b.heading("mark")
        .action("hookshot hook", [this]() noexcept { (void)mark(MarkSource::Hook); })
        .hint("L: mark the hook out now, or where it got to on the last shot")
        .action("free camera", [this]() noexcept { (void)mark(MarkSource::Freecam); })
        .hint("L: mark where the free camera is (debug > free camera)")
        .action("actor browser", [this]() noexcept { (void)mark(MarkSource::Browser); })
        .hint("L: mark the actor the browser's beam is on, or the spot it looks at")
        .end_group()
        .setting_toggle("show markers", show_markers)
        .hint("draw the markers ticked below; off: none of them (each keeps its own tick)")
        .log_label("markers:")
        .setting_toggle("show beam", show_beams)
        .hint("a magenta beam up from each marker's ring, to find it from afar")
        .log_label("marker beams:")
        .indent(2)
        .heading("markers");
    if (!g_list.empty()) {
      b.dynamic_value("", [this](StringSink& out) noexcept { format_line(-1, out); })
          .grid(true, kColName);
    }
    if (const auto* p = app::menu_system().page(list_page_id_))
      first_row_ = p->items.size();
    for (usize i = 0; i < g_list.size(); ++i) {
      b.dynamic_value(
           "", [this, i](StringSink& out) noexcept { format_line(static_cast<i32>(i), out); },
           true, [this, i]() noexcept { press(i); }, [this](int dir) noexcept { set_part(dir); })
          .activate_on_press()
          .cursor([](i16& start, i16& len) noexcept {
            return markers_feature().marker_cursor(start, len);
          })
          .grid(true, kColName)
          .gfx_icon(render::gfx_icon::kRemove)
          .hint(kPartHints[static_cast<usize>(part_)]);
    }
    if (g_list.empty())
      b.label("none yet");
    b.end_group()
        .action("read the markers file again", [this]() noexcept { (void)reload(); })
        .hint("L: sd:/sloperinaGZ/markers.txt, after editing it by hand (its lines: shown, x, y, "
              "z, map, name)");
    if (hsstore_feature().set_storage_available()) {
      b.dynamic_value(
           "set hookshot storage",
           [this](StringSink& out) noexcept { format_hss_marker(out); }, true,
           [this]() noexcept { activate_hss_marker(); },
           [this](int dir) noexcept { step_hss_marker(dir); })
          .activate_on_press()
          .hint("L: store the hookshot at this marker's coordinates; d-left/right: pick marker (1.0.0)");
    }
    b.back("return");
  });
}

// --- a marker's own page ------------------------------------------------------------------------

void MarkersFeature::open_edit(usize i) noexcept {
  if (i >= g_list.size())
    return;
  auto& ms = app::menu_system();
  auto* p = ms.page(edit_page_id_);
  if (!p)
    return;
  editing_ = i;
  g_edit_shown = i;
  g_edit_title.assign(g_list[i].name.view());
  p->title = g_edit_title.view();
  p->cursor = 0;
  ms.goto_page(edit_page_id_);
}

void MarkersFeature::move_axis(usize axis, int steps) noexcept {
  if (editing_ >= g_list.size())
    return;
  const f64 delta = static_cast<f64>(steps) * kStepVals[static_cast<usize>(step_)];
  const f32 value = static_cast<f32>(static_cast<f64>(axis_of(g_list[editing_].pos, axis)) + delta);
  set_axis(editing_, axis, value);
  platform::log_printf("markers: %s %c %+.2f to %.2f", g_list[editing_].name.c_str(), "xyz"[axis],
                       delta, static_cast<double>(value));
}

void MarkersFeature::build_edit_page() noexcept {
  auto& ms = app::menu_system();
  const auto id = ms.create_page(g_edit_title.view());
  if (!id)
    return;
  edit_page_id_ = *id;
  app::MenuBuilder b(ms, edit_page_id_);
  for (usize axis = 0; axis < 3; ++axis) {
    // The number is in steps; it shows the marker's coordinate in metres.
    b.number(
         kAxisLabels[axis],
         [this, axis]() noexcept -> i32 {
           if (editing_ >= g_list.size())
             return app::kNumUnknown;
           const f64 steps = static_cast<f64>(axis_of(g_list[editing_].pos, axis)) /
                             kStepVals[static_cast<usize>(step_)];
           if (steps > 1e9 || steps < -1e9)
             return app::kNumUnknown;
           return static_cast<i32>(steps < 0 ? steps - 0.5 : steps + 0.5);
         },
         [this, axis](i32 steps) noexcept {
           if (editing_ >= g_list.size())
             return;
           const f64 now = static_cast<f64>(axis_of(g_list[editing_].pos, axis)) /
                           kStepVals[static_cast<usize>(step_)];
           if (now > 1e9 || now < -1e9)
             return;
           move_axis(axis, steps - static_cast<i32>(now < 0 ? now - 0.5 : now + 0.5));
         },
         std::numeric_limits<i32>::min() + 1)
        .number_format(kAxisText[axis])
        .hint(kAxisHints[axis])
        .log_label("");  // move_axis logs it
  }
  b.choice("step (m)", step_, kStepLabels)
      .hint("how far each press of x, y or z moves the marker")
      .action("go to",
              [this]() noexcept {
                if (goto_marker(editing_))
                  app::menu_system().set_open(false);
              })
      .hint("L: take Link to the marker, in this map (as load position moves him)")
      .dynamic_value("",
                     [this](StringSink& out) noexcept {
                       out.cat(app::tr("marked in"), " ");
                       const std::string_view map =
                           editing_ < g_list.size() ? map_text(g_list[editing_]) : std::string_view{};
                       out.append(map.empty() ? std::string_view{"?"} : map);
                     })
      .footer_rows(1);
}

void MarkersFeature::on_menu(app::MenuBuilder& root) noexcept {
  root.submenu("debug", [this](app::MenuBuilder& d) {
    d.submenu("mark coordinates", [this](app::MenuBuilder& m) {
       list_page_id_ = m.page_id();
       rebuild_list_page();
     }).hint("magenta markers at the hookshot's hook, the free camera or the actor browser, kept on the SD card");
  });
  build_edit_page();
}

bool MarkersFeature::remote_markers(std::string_view args, StringSink& out) noexcept {
  if (args == "count") {
    out.cat(static_cast<i64>(g_list.size()));
    return true;
  }
  if (args == "clear") {
    clear();
    out.cat("ok");
    return true;
  }
  if (args == "save") {
    if (!save_file(platform::sd_fs()))
      return app::reply_err(out, "markers save failed");
    out.cat("ok");
    return true;
  }
  if (args == "load") {
    if (!load_file(platform::sd_fs()))
      return app::reply_err(out, "markers load failed");
    out.cat("ok");
    return true;
  }
  return app::reply_err(out, "markers <count|clear|save|load>");
}

std::span<const app::FeatureVerb> MarkersFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{app::feature_verb("markers", &MarkersFeature::remote_markers)};
  return kVerbs;
}

}  // namespace gz::features
