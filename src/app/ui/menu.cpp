#include "app/ui/menu.hpp"

#include <algorithm>

#include "app/binds.hpp"
#include "app/lang.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/osk.hpp"
#include "core/string.hpp"
#include "platform/log.hpp"
#include "render/game_image.hpp"
#include "render/gpu/ui_text.hpp"
#include "render/scene_depth.hpp"

namespace gz::app {

namespace {

constexpr usize kMinVisibleRows = 6;
constexpr usize kMaxVisibleRows = render::kPanelRows;
// The menu's grid in cells: items (and the hint) start at kItemCol; hints wrap at the panel's width,
// but at least kHintMinW wide, in at most kHintMaxRows rows; the breadcrumb takes at most
// kTitleMaxRows rows.
constexpr usize kGfxCols = 64;
constexpr usize kItemCol = 2;
constexpr usize kMenuIndent = 2;
constexpr usize kHintMinW = 36;
constexpr usize kHintMaxRows = 4;
constexpr usize kTitleMaxRows = 3;
constexpr usize kMinScrollRows = 3;  // the scrolling part of the list always gets this many rows
constexpr usize kMaxPartHints = 8;
constexpr usize kWrapMinW = 8;
constexpr usize kPictureCells = 3;  // the game's picture of the item and a space
constexpr i32 kNumberBigStep = 10;  // d-left/right with L held

constinit MenuSystem g_menu{};

struct ItemPool {
  std::array<std::array<MenuItem, kMenuChunkItems>, kMenuChunks> chunks{};
  FixedVec<u16, kMenuChunks> given_back{};
  usize n_used = 0;  // chunks handed out at least once
};
constinit ItemPool g_items{};

// What the selected item's controls do (in English): its part's hint, its own hint ("" none), or
// one for its kind.
std::string_view default_hint_for(const MenuItem& it) noexcept {
  if (const auto* b = std::get_if<ButtonsData>(&it.data);
      b && b->n_parts > 1 && b->part < b->n_parts && b->part < b->part_hints.size() &&
      !b->part_hints[b->part].empty())
    return b->part_hints[b->part];
  if (it.hint.data() != nullptr)
    return it.hint;
  return std::visit(Overloaded{
                        [](const IntRangeData& ir) -> std::string_view {
                          return ir.on_fill ? "d-left/right: change (L held: by 10)   L: fill"
                                            : "d-left/right: change (L held: by 10)";
                        },
                        [](const NumberData& nd) -> std::string_view {
                          return nd.fill ? "d-left/right: change (L held: by 10)   L: fill"
                                         : "d-left/right: change (L held: by 10)";
                        },
                        [](const ChoiceData&) -> std::string_view {
                          return "d-left/right or L: change";
                        },
                        [](const BindData& bd) -> std::string_view {
                          if (bd.cmd < Command::Count &&
                              kCommandMeta[static_cast<usize>(bd.cmd)].required) {
                            return "L: rebind (press the new buttons in order, let go, then L to "
                                   "keep it; needed: can't be unbound)";
                          }
                          return "L: rebind (press the new buttons in order, let go, then L to keep "
                                 "it)   L held: unbound";
                        },
                        [](const auto&) -> std::string_view { return {}; },
                    },
                    it.data);
}

void format_int_value(const IntRangeData& ir, i32 val, StringSink& out) noexcept {
  if (ir.format)
    ir.format(val, out);
  else
    out.cat(val);
}

// A number's "/ max", drawn after its value's chevrons.
void append_max(FixedString<40>& value, i32 max) noexcept {
  FixedString<16> after;
  after.cat("/ ", max);
  value.push_back(render::gpu::kValueAfter);
  value.append(after.view());
}

// The game's pictures of the item are drawn before its label, with room for them unless none of
// them can come (its own, or an option's choices').
bool picture_shown(const MenuItem& it) noexcept {
  if (it.icon == render::GamePic::None)
    return false;
  if (!render::game_image_lost(it.icon))
    return true;
  if (const auto* ch = std::get_if<ChoiceData>(&it.data)) {
    for (const render::GamePic pic : ch->choice_icons)
      if (pic != render::GamePic::None && !render::game_image_lost(pic))
        return true;
  }
  return false;
}

render::GamePic effective_icon(const MenuItem& it) noexcept {
  if (!picture_shown(it))
    return render::GamePic::None;
  if (const auto* ch = std::get_if<ChoiceData>(&it.data)) {
    if (ch->has_binding() && !ch->choice_icons.empty()) {
      const i32 idx = ch->read_index();
      if (idx >= 0 && static_cast<usize>(idx) < ch->choice_icons.size())
        return ch->choice_icons[static_cast<usize>(idx)];
    }
  }
  return it.icon;
}

// In a run of items (between two lines of text, at one indent) the labels line up round the game's
// pictures of items: each item starts as far in as the run's pictures push the labels after them, less
// its own. A checkbox doesn't push the others in. Not "return", nor rows laid out by their own text (an
// icon first, a grid row, no label).
bool selectable(const MenuItem& it) noexcept {
  if (std::holds_alternative<LabelData>(it.data) || std::holds_alternative<HeadingData>(it.data))
    return false;
  const auto* dv = std::get_if<DynamicValueData>(&it.data);
  return !dv || dv->selectable;
}

bool lines_up(const MenuItem& it) noexcept {
  return selectable(it) && !std::holds_alternative<BackData>(it.data) && it.gfx_icon == 0 &&
         !it.grid && !it.label.empty();
}

usize picture_lead(const MenuItem& it) noexcept { return picture_shown(it) ? kPictureCells : 0; }

usize label_pad(const MenuPage& p, usize index) noexcept {
  const MenuItem& it = p.items[index];
  if (!lines_up(it))
    return 0;
  usize most = picture_lead(it);
  for (int dir = -1; dir <= 1; dir += 2) {
    for (isize i = static_cast<isize>(index) + dir; i >= 0 && i < static_cast<isize>(p.items.size()); i += dir) {
      const MenuItem& o = p.items[static_cast<usize>(i)];
      if (!selectable(o) || o.indent != it.indent)
        break;
      if (lines_up(o) && picture_lead(o) > most)
        most = picture_lead(o);
    }
  }
  return most - picture_lead(it);
}

// The characters more a number's value can take than it does now (its maximum's).
usize number_reserve(const MenuItem& it) noexcept {
  FixedString<24> now, most;
  if (const auto* ir = std::get_if<IntRangeData>(&it.data); ir && ir->ptr && !ir->format) {
    now.cat(*ir->ptr);
    most.cat(ir->max_val);
  } else if (const auto* nd = std::get_if<NumberData>(&it.data); nd && nd->max && !nd->format && nd->get) {
    const i32 v = nd->get(), max = nd->max();
    if (v == kNumUnknown || max == kNumUnknown)
      return 0;
    now.cat(v);
    most.cat(max);
  }
  return most.size() > now.size() ? most.size() - now.size() : 0;
}

// Translates `raw` and expands its "{key}" placeholders.
template <usize N>
FixedString<N> expand_tr(std::string_view raw) noexcept {
  FixedString<N> out;
  auto sink = out.sink();
  binds().expand(tr(raw), sink);
  return out;
}

// Item count excluding footer rows (a footer as big as the page is none).
usize list_end_of(const MenuPage& p) noexcept {
  return p.footer > 0 && p.footer < p.items.size() ? p.items.size() - p.footer : p.items.size();
}

bool is_heading(const MenuItem& it) noexcept { return std::holds_alternative<HeadingData>(it.data); }

bool is_number(const MenuItem& it) noexcept {
  return std::holds_alternative<IntRangeData>(it.data) || std::holds_alternative<NumberData>(it.data);
}

// A number moved by `step`. Single steps wrap round (when there's a maximum); big steps
// (L held) stop at the ends, and wrap only when already at one.
i32 stepped_number(i32 value, i32 step, i32 min, i32 max, bool has_max) noexcept {
  if (step < -1) {
    if (value == min && has_max)
      return max;
    return std::max(value + step, min);
  }
  if (step > 1) {
    if (has_max && value == max)
      return min;
    return has_max && value + step > max ? max : value + step;
  }
  value += step;
  if (value < min)
    return has_max ? max : min;
  if (has_max && value > max)
    return min;
  return value;
}

// Word-wraps `text` (split at '\n' too) to `width` cells; a wrapped line keeps its line's indent.
// Returns the lines (at least 1); `longest` gets the longest. With `out`, the lines go there.
usize wrap_text(std::string_view text, usize width, usize max_lines, usize* longest,
                std::span<FixedString<kGfxCols + 1>> out = {}) noexcept {
  usize n_lines = 0;
  if (longest)
    *longest = 0;
  usize at = 0;
  while (n_lines < max_lines) {
    usize line_end = at;
    while (line_end < text.size() && text[line_end] != '\n')
      ++line_end;
    usize indent = 0;
    while (at + indent < line_end && text[at + indent] == ' ')
      ++indent;
    usize p = at;
    bool first_piece = true;
    do {
      const usize pad = first_piece ? 0 : indent;
      if (!first_piece)
        while (p < line_end && text[p] == ' ')
          ++p;
      const usize room = width < pad + kWrapMinW ? kWrapMinW : width - pad;
      usize piece_end = line_end - p > room ? p + room : line_end;
      if (piece_end < line_end) {  // back to the last space, if there's one (not in the indent)
        const usize earliest = p + (first_piece ? indent : 0);
        usize space = piece_end;
        while (space > earliest && text[space] != ' ')
          --space;
        if (space > earliest)
          piece_end = space;
      }
      const usize piece_len = piece_end - p;
      if (n_lines < out.size()) {
        out[n_lines].clear();
        for (usize k = 0; k < pad; ++k)
          out[n_lines].push_back(' ');
        out[n_lines].append(sv_slice(text, p, piece_len));
      }
      if (longest && pad + piece_len > *longest)
        *longest = pad + piece_len;
      ++n_lines;
      p = piece_end;
      first_piece = false;
    } while (p < line_end && n_lines < max_lines);
    if (line_end >= text.size())
      break;
    at = line_end + 1;
  }
  return n_lines ? n_lines : 1;
}

void measure_hint(std::string_view hint, usize wrap_w, usize& rows, usize& width) noexcept {
  if (hint.empty())
    return;
  usize longest = 0;
  const usize n = wrap_text(hint, wrap_w, kHintMaxRows, &longest);
  rows = std::max(rows, n);
  width = std::max(width, longest);
}

// The breadcrumb of `path` (root first) in up to kTitleMaxRows lines of at most `width` cells:
// menus joined by " > ", a line broken after a " >" with the next indented 2. Too many lines: the
// start is dropped for "...". Returns the number of lines.
usize crumb_lines(std::span<const std::string_view> path, usize width,
                  std::span<FixedString<kGfxCols + 1>> out) noexcept {
  const usize depth = path.size();
  for (usize first = 0; first < depth; ++first) {
    usize row = 0;
    bool fits = true;
    out[0].clear();
    if (first != 0)
      out[0].append("...");
    for (usize i = first; i < depth; ++i) {
      const std::string_view title = path[i];
      usize title_len = title.size();
      bool line_start = i == first && first == 0;  // the very first name: nothing before it
      if (!line_start && out[row].size() + 3 + title_len > width) {
        // " > name" doesn't fit: end this line with " >" and go on on the next
        if (out[row].size() + 2 > width || row + 1 >= kTitleMaxRows) {
          fits = false;
          break;
        }
        out[row].append(" >");
        ++row;
        out[row].assign("  ");
        line_start = true;
      }
      const usize sep_w = line_start ? 0 : 3;
      if (out[row].size() + sep_w + title_len > width) {  // one name wider than the line: cut it
        if (width < out[row].size() + sep_w + 1) {
          fits = false;
          break;
        }
        title_len = width - out[row].size() - sep_w;
      }
      if (!line_start)
        out[row].append(" > ");
      out[row].append(sv_slice(title, 0, title_len));
    }
    if (fits)
      return row + 1;
  }
  out[0].assign(sv_slice(depth ? path[depth - 1] : std::string_view{}, 0, width));
  return 1;
}


// Until the first on-screen drawing, the menu is written to the log as text, "> " before the
// selected row: at once when the selection or title changes, otherwise at most every 2 s.
constexpr int kMenuLogInterval = 120;
constinit u32 g_logged_menu_hash = 0;
constinit u32 g_logged_selection = 0;
constinit int g_frames_since_logged = 0;

u32 fnv(u32 h, std::string_view s) noexcept {
  for (const char c : s)
    h = (h ^ static_cast<u8>(c)) * 16777619u;
  return h;
}

// A menu character as plain text for the log (the icons as look-alikes).
char plain_char(u8 ch) noexcept {
  switch (ch) {
    case 0x01: return 'o';  // the checkbox, off
    case 0x02: return 'x';  // on
    case render::gfx_icon::kRemove: return '-';
    case render::gfx_icon::kFolder: return '+';
    case render::gfx_icon::kFolderAdd: return '+';
    case render::gfx_icon::kFolderRemove: return '-';
    case render::gfx_icon::kFolderUp: return '^';
    case render::gfx_icon::kSave:
    case render::gfx_icon::kSaveHere:
    case render::gfx_icon::kSaveAdd: return 'S';
    case render::gfx_icon::kWrench: return '*';
    case render::gfx_icon::kUp: return '^';
    case render::gfx_icon::kDown: return 'v';
    case render::gfx_icon::kAdd: return '+';
    case render::gfx_icon::kLock: return 'L';
    case render::gfx_icon::kUnlock: return 'U';
    case render::gfx_icon::kLeft: return '<';
    case render::gfx_icon::kRight: return '>';
    case 0:
    case 0x0E:  // the game's picture of an item
    case 0x03: return ' ';  // a two-cell icon's second cell
    default: return static_cast<char>(ch);
  }
}

void log_menu(const render::TextPanel* menu) noexcept {
  if (render::drawn_on_screen())
    return;
  if (!menu) {
    if (g_logged_menu_hash)
      platform::log_printf("---- menu closed ----");
    g_logged_menu_hash = 0;
    g_logged_selection = 0;
    return;
  }
  auto row_text = [&](usize r) noexcept {
    const auto& rm = menu->row_meta[r];
    FixedString<render::kPanelCols + 1> line;
    if (rm.kind == render::RowKind::Title) {
      for (const char ch : cstr_view(rm.label.data(), rm.label.size()))
        line.push_back(ch == '\n' ? ' ' : plain_char(static_cast<u8>(ch)));
      return line;
    }
    if (rm.kind == render::RowKind::Gap)
      return line;
    line.append(rm.selected ? "> " : "  ");
    for (u8 i = 0; i < rm.indent; ++i)
      line.append("  ");
    for (const char ch : cstr_view(rm.label.data(), rm.label.size()))
      line.push_back(plain_char(static_cast<u8>(ch)));
    const std::string_view val = cstr_view(rm.value.data(), rm.value.size());
    if (rm.kind == render::RowKind::ToggleOn || rm.kind == render::RowKind::ToggleOff) {
      line.append(rm.kind == render::RowKind::ToggleOn ? " [on]" : " [off]");
    } else if (!val.empty()) {
      line.push_back(' ');
      for (const char ch : val)
        line.push_back(plain_char(static_cast<u8>(ch)));
    }
    return line;
  };
  u32 hash = 2166136261u;
  u32 selection = 2166136261u;
  for (usize r = 0; r < menu->rows && r < render::kPanelRows; ++r) {
    const auto line = row_text(r);
    hash = fnv(hash, line.view());
    if (r == 0 || menu->row_meta[r].selected)
      selection = fnv(selection, line.view());
  }
  hash = fnv(hash, std::string_view(menu->hint.data()));
  ++g_frames_since_logged;
  if (hash == g_logged_menu_hash ||
      (selection == g_logged_selection && g_frames_since_logged < kMenuLogInterval))
    return;
  g_logged_menu_hash = hash;
  g_logged_selection = selection;
  g_frames_since_logged = 0;
  platform::log_printf("---- menu ----");
  for (usize r = 0; r < menu->rows && r < render::kPanelRows; ++r)
    platform::log_printf("%s", row_text(r).c_str());
  if (menu->hint[0])
    platform::log_printf("  %s", menu->hint.data());
}

}  // namespace

MenuSystem& menu_system() noexcept { return g_menu; }

bool MenuItems::full() const noexcept {
  if (count_ >= kMaxItemsPerPage)
    return true;
  return count_ % kMenuChunkItems == 0 && g_items.given_back.empty() && g_items.n_used >= kMenuChunks;
}

MenuItem& MenuItems::operator[](usize i) noexcept {
  return g_items.chunks[chunks_[i / kMenuChunkItems] - 1u][i % kMenuChunkItems];
}

const MenuItem& MenuItems::operator[](usize i) const noexcept {
  return g_items.chunks[chunks_[i / kMenuChunkItems] - 1u][i % kMenuChunkItems];
}

bool MenuItems::push_back(const MenuItem& it) noexcept {
  if (full())
    return false;
  if (count_ % kMenuChunkItems == 0) {
    u16 chunk = 0;
    if (!g_items.given_back.empty()) {
      chunk = g_items.given_back.back();
      g_items.given_back.pop_back();
    } else {
      chunk = static_cast<u16>(g_items.n_used++);
    }
    chunks_[count_ / kMenuChunkItems] = static_cast<u16>(chunk + 1u);
  }
  (*this)[count_++] = it;
  return true;
}

void MenuItems::clear() noexcept {
  for (u16& c : chunks_) {
    if (c != 0)
      g_items.given_back.push_back(static_cast<u16>(c - 1u));
    c = 0;
  }
  count_ = 0;
}

void MenuItems::reset_pool() noexcept {
  g_items.given_back.clear();
  g_items.n_used = 0;
}

void MenuSystem::reset() noexcept {
  render::gpu::set_ui_translator([](std::string_view en) noexcept { return tr(en); });
  pages_.clear();
  MenuItems::reset_pool();
  stack_.clear();
  current_ = 0;
  open_ = false;
  select_held_ = false;
  select_used_as_mod_ = false;
  stop_edit();
  (void)create_page("sloperinaGZ");
}

std::optional<u16> MenuSystem::create_page(std::string_view title) noexcept {
  if (pages_.full())
    return std::nullopt;
  const auto id = static_cast<u16>(pages_.size());
  pages_.push_back(MenuPage{.title = title});
  return id;
}

void MenuSystem::rebuild_page(u16 page_id, SmallFn<void(MenuBuilder&)> build) noexcept {
  MenuPage* p = page(page_id);
  if (!p)
    return;
  p->items.clear();
  MenuBuilder b(*this, page_id);
  build(b);
  ensure_valid_cursor(*p);
}

MenuPage* MenuSystem::page(u16 id) noexcept {
  return id < pages_.size() ? &pages_[id] : nullptr;
}

usize MenuSystem::effective_visible_rows() const noexcept {
  const i32 fit = render::menu_rows_fit();
  if (fit <= 0)  // not measured yet: the whole grid
    return kMaxVisibleRows;
  return std::clamp(static_cast<usize>(fit), kMinVisibleRows, kMaxVisibleRows);
}

void MenuSystem::item_line(const MenuItem& it, StringSink& out) noexcept {
  // as long as the line on the menu's grid: an icon (two cells for a folder or a floppy) and a space before the
  // whole line, a checkbox's two cells, the game's picture (two cells) and a space before the label
  FixedString<128> label;
  if (picture_shown(it))
    label.append("## ");
  label.append(expand_tr<128>(it.label).view());
  if (const u8 k = it.gfx_icon; k != 0)
    out.append(k == render::gfx_icon::kFolder || (k >= render::gfx_icon::kFolderAdd && k <= render::gfx_icon::kSaveAdd)
                   ? "#. "
                   : "# ");
  std::visit(Overloaded{
                 [&](const SubmenuData&) noexcept { out.cat(label.view(), " >"); },
                 [&](const ToggleData& t) noexcept {
                   out.append(t.has_binding() && t.read() ? "[x" : "[ ");
                   if (t.text) {
                     FixedString<64> v;
                     auto vs = v.sink();
                     t.text(vs);
                     out.cat(label.view());
                     for (usize k = label.size(); k < 13; ++k)
                       out.push_back(' ');
                     out.cat(' ', v.view());
                   } else {
                     out.append(label.view());
                   }
                 },
                 [&](const ChoiceData& ch) noexcept {
                   const i32 idx = ch.has_binding() ? ch.read_index() : -1;
                   const std::string_view v = idx >= 0 && static_cast<usize>(idx) < ch.options.size()
                                                  ? tr(ch.options[static_cast<usize>(idx)])
                                                  : std::string_view("-");
                   out.cat(label.view(), "  < ", v, " >");
                 },
                 [&](const IntRangeData& ir) noexcept {
                   if (!ir.ptr) {
                     out.append(label.view());
                     return;
                   }
                   out.cat(label.view(), "  < ");
                   format_int_value(ir, *ir.ptr, out);
                   out.append(" >");
                   if (!ir.format)
                     out.cat(" / ", ir.max_val);
                 },
                 [&](const NumberData& nd) noexcept {
                   const i32 v = nd.get ? nd.get() : kNumUnknown;
                   out.cat(label.view(), "  < ");
                   if (v == kNumUnknown)
                     out.append("-");
                   else if (nd.format)
                     nd.format(v, out);
                   else
                     out.cat(v);
                   out.append(" >");
                   const i32 max = nd.max ? nd.max() : kNumUnknown;
                   if (nd.max && max != kNumUnknown && v != kNumUnknown && !nd.format)
                     out.cat(" / ", max);
                 },
                 [&](const DynamicValueData& dv) noexcept {
                   FixedString<128> v;
                   if (dv.format) {
                     auto vs = v.sink();
                     dv.format(vs);
                   }
                   if (label.empty())
                     out.append(v.view());
                   else if (v.empty())
                     out.append(label.view());
                   else
                     out.cat(label.view(), "  ", v.view());
                 },
                 [&](const ActionData& a) noexcept {
                   if (!a.text) {
                     out.append(label.view());
                     return;
                   }
                   FixedString<96> v;
                   auto vs = v.sink();
                   a.text(vs);
                   out.cat(label.view(), "  ", v.view());
                 },
                 [&](const ButtonsData& b) noexcept {
                   if (b.text)
                     b.text(out);
                   else
                     out.append(label.view());
                 },
                 [&](const BindData& bd) noexcept {
                   out.append(label.view());
                   if (bd.cmd < Command::Count)
                     out.cat("  < ", format_bind(binds().bind(bd.cmd)).view(), " >");
                 },
                 [&](const auto&) noexcept { out.append(label.view()); },
             },
             it.data);
}

MenuSystem::Measured MenuSystem::measure(const MenuPage& p) const noexcept {
  Measured me{};
  me.title_rows = 1;
  me.hint_rows = 1;
  // The widest item line (from column 0), and a list inside's longest line.
  for (usize i = 0; i < p.items.size(); ++i) {
    const MenuItem& it = p.items[i];
    FixedString<kGfxCols * 2> line;
    auto sink = line.sink();
    item_line(it, sink);
    usize w = kItemCol + static_cast<usize>(it.indent) * kMenuIndent + label_pad(p, i) + line.size() +
              number_reserve(it);
    if (const auto* ch = std::get_if<ChoiceData>(&it.data)) {  // room for its longest choice
      usize longest = 0;
      for (const auto opt : ch->options)
        longest = std::max(longest, tr(opt).size());
      const i32 idx = ch->has_binding() ? ch->read_index() : -1;
      const usize now = idx >= 0 && static_cast<usize>(idx) < ch->options.size()
                            ? tr(ch->options[static_cast<usize>(idx)]).size()
                            : 1;
      w += longest > now ? longest - now : 0;
    }
    me.items_w = std::max(me.items_w, w);
  }
  if (!p.inner_widest.empty()) {
    const usize w = kItemCol + static_cast<usize>(p.inner_indent) * kMenuIndent + p.inner_widest.size();
    me.items_w = std::max(me.items_w, w);
  }
  const usize wrap_w = me.items_w < kItemCol + kHintMinW ? kHintMinW : me.items_w - kItemCol;
  me.wrap_w = std::min(wrap_w, kGfxCols - kItemCol);
  // The rows of the biggest hint any item of the page can show, so the panel keeps one size.
  usize hint_w = 0;
  for (const MenuItem& it : p.items) {
    measure_hint(expand_tr<256>(default_hint_for(it)).view(), me.wrap_w, me.hint_rows, hint_w);
    measure_hint(expand_tr<256>(it.edit_hint).view(), me.wrap_w, me.hint_rows, hint_w);
    if (const auto* b = std::get_if<ButtonsData>(&it.data))
      for (usize k = 0; k < b->n_parts && k < b->part_hints.size() && k < kMaxPartHints; ++k)
        measure_hint(expand_tr<256>(b->part_hints[k]).view(), me.wrap_w, me.hint_rows, hint_w);
  }
  if (edit_fn_ && !edit_hint_.empty())
    measure_hint(expand_tr<256>(edit_hint_).view(), me.wrap_w, me.hint_rows, hint_w);
  if (p.scroll_text)
    measure_hint(expand_tr<256>("d-up/down: scroll   L: return").view(), me.wrap_w, me.hint_rows,
                 hint_w);
  me.hint_w = hint_w;
  // The breadcrumb, wrapped to the panel's width.
  const usize title_w = std::clamp(std::max(me.items_w, kItemCol + hint_w), kItemCol + kHintMinW, kGfxCols);
  std::array<std::string_view, kMaxMenuDepth> path{};
  usize depth = 0;
  for (const u16 id : stack_)
    if (id < pages_.size() && depth < path.size())
      path[depth++] = tr(pages_[id].title);
  if (depth == 0)
    path[depth++] = tr(p.title);
  me.title_rows = crumb_lines({path.data(), depth}, title_w, me.crumb);
  return me;
}

MenuSystem::OverLayout MenuSystem::over_layout(std::string_view title, usize items_w,
                                               std::span<const std::string_view> hints) const noexcept {
  OverLayout l{};
  const usize wrap_w = std::min(items_w < kItemCol + kHintMinW ? kHintMinW : items_w - kItemCol,
                                kGfxCols - kItemCol);
  usize hint_w = 0;
  for (const std::string_view h : hints)
    measure_hint(expand_tr<256>(h).view(), wrap_w, l.hint_rows, hint_w);
  const usize title_w = std::clamp(std::max(items_w, kItemCol + hint_w), kItemCol + kHintMinW, kGfxCols);
  std::array<std::string_view, kMaxMenuDepth> path{};
  usize depth = 0;
  if (open_)
    for (const u16 id : stack_)
      if (id < pages_.size() && depth + 1 < path.size())
        path[depth++] = tr(pages_[id].title);
  path[depth++] = tr(title);
  std::array<FixedString<kGfxCols + 1>, kTitleMaxRows> lines{};
  l.title_rows = crumb_lines({path.data(), depth}, title_w, lines);
  usize width = std::max(items_w, kItemCol + hint_w);
  for (usize k = 0; k < l.title_rows; ++k) {
    if (k > 0)
      l.crumb.push_back('\n');
    l.crumb.append(lines[k].view());
    width = std::max(width, lines[k].size());
  }
  l.cols = std::min(width, kGfxCols);
  return l;
}

void MenuSystem::ensure_valid_cursor(MenuPage& p) noexcept {
  if (p.items.empty()) {
    p.cursor = 0;
    p.scroll = 0;
    return;
  }
  const usize list_end = list_end_of(p);
  if (list_end == 0) {
    p.cursor = 0;
    p.scroll = 0;
    return;
  }
  if (p.cursor >= list_end)
    p.cursor = list_end - 1;
  if (!is_selectable(p.items[p.cursor])) {
    // A row that can't be chosen: the next one down that can, else the nearest one up.
    const usize from = p.cursor;
    bool found = false;
    for (usize i = from; i < list_end && !found; ++i) {
      if ((found = is_selectable(p.items[i])))
        p.cursor = i;
    }
    for (usize i = from; i-- > 0 && !found;) {
      if ((found = is_selectable(p.items[i])))
        p.cursor = i;
    }
    // a row of buttons reached from a line that isn't one: on its first button
    if (auto* b = found ? std::get_if<ButtonsData>(&p.items[p.cursor].data) : nullptr; b && b->n_parts > 1)
      b->part = 0;
  }
  update_scroll(p);
}

// Measured again for another page, when its items change, with a button held, every 30 frames
// (render counts them), and when the breadcrumb's pages or the edit's hint change.
const MenuSystem::Measured& MenuSystem::measured(const MenuPage& p) const noexcept {
  u32 key = 2166136261u;
  for (const u16 id : stack_)
    key = (key ^ id) * 16777619u;
  key = (key ^ (edit_fn_ ? 1u : 0u)) * 16777619u;
  key = (key ^ static_cast<u32>(reinterpret_cast<uptr>(edit_hint_.data()))) * 16777619u;
  key = (key ^ static_cast<u32>(edit_hint_.size())) * 16777619u;
  const bool same = measured_n_ != 0 && measured_for_ == &p && measured_n_ == p.items.size() + 1 &&
                    measured_key_ == key;
  if (same && !input_held_ && measured_age_ < 30)
    return measured_;
  measured_ = measure(p);
  measured_for_ = &p;
  measured_n_ = p.items.size() + 1;
  measured_key_ = key;
  measured_age_ = 0;
  return measured_;
}

MenuSystem::ScrollLayout MenuSystem::compute_scroll_layout(const MenuPage& p) const noexcept {
  // The rows that fit on screen less the title and a blank above the items, and a blank and the
  // hint below them (always room for the hint, so the list doesn't jump); the lines under the list
  // (footer), a blank above them, take theirs too.
  const Measured& me = measured(p);
  ScrollLayout l;
  const usize n = p.items.size();
  const usize footer = p.footer > 0 && p.footer < n ? p.footer : 0;
  l.list_end = n - footer;
  const usize rows = effective_visible_rows();
  const usize taken = me.title_rows + 1 + 1 + me.hint_rows + (footer ? footer + 1 : 0);
  usize visible = std::max(rows > taken ? rows - taken : 0, kMinScrollRows);
  // The first `pinned` items stay at the top, the last `pinned_end` of the list under the rows
  // that scroll, if a few rows are left to scroll.
  usize pinned = 0;
  if (p.pinned > 0 && p.pinned < l.list_end && visible >= p.pinned + kMinScrollRows)
    pinned = p.pinned;
  visible -= pinned;
  usize pinned_end = 0;
  if (p.pinned_end > 0 && p.pinned_end < l.list_end - pinned && visible >= p.pinned_end + kMinScrollRows)
    pinned_end = p.pinned_end;
  visible -= pinned_end;
  l.scroll_start = pinned;
  l.scroll_end = l.list_end - pinned_end;
  l.scroll_count = l.scroll_end > l.scroll_start ? l.scroll_end - l.scroll_start : 0;
  l.avail = visible;
  return l;
}

// Keeps the selection in view in the scrolling rows. p.scroll counts from the first of them.
void MenuSystem::update_scroll(MenuPage& p) noexcept {
  const ScrollLayout l = compute_scroll_layout(p);
  const usize pinned = l.scroll_start, end = l.scroll_end, visible = l.avail;
  usize scroll = pinned + p.scroll;
  if (p.cursor >= end) {  // on an item pinned at the end: only kept in range
    if (scroll + visible > end)
      scroll = end > visible + pinned ? end - visible : pinned;
    scroll = std::max(scroll, pinned);
    p.scroll = scroll - pinned;
    return;
  }
  // Headings and text just above the cursor come into view with it, and the read-only lines
  // under it (under a menu's return), up to the rows pinned at the end.
  usize top = p.cursor;
  while (top > pinned && !is_selectable(p.items[top - 1]) && p.cursor - (top - 1) < visible)
    --top;
  usize bottom = p.cursor;
  while (bottom + 1 < end && !is_selectable(p.items[bottom + 1]) && bottom + 1 - top < visible)
    ++bottom;
  if (p.scroll_text) {
    // scrolled by the d-pad: only kept in range
  } else if (top < scroll) {
    scroll = top;
  } else if (bottom >= scroll + visible) {
    scroll = bottom - visible + 1;
  }
  if (scroll + visible > end)
    scroll = end > visible ? end - visible : 0;
  scroll = std::max(scroll, pinned);
  p.scroll = scroll - pinned;
}

void MenuSystem::finalize_pages() noexcept {
  for (usize i = 0; i < pages_.size(); ++i) {
    auto& p = pages_[i];
    if (i > 0) {
      const usize list_end = list_end_of(p);
      bool has_back = false;
      for (usize k = 0; k < list_end && !has_back; ++k)
        has_back = std::holds_alternative<BackData>(p.items[k].data);
      if (!has_back && !p.items.full()) {
        // Insert return before the footer rows (appending when there are none).
        p.items.push_back(MenuItem{});
        for (usize k = p.items.size() - 1; k > list_end; --k)
          p.items[k] = p.items[k - 1];
        p.items[list_end] = MenuItem{.label = "return", .indent = 0, .data = BackData{}};
      }
    }
    ensure_valid_cursor(p);
  }
}

void MenuSystem::rebuild_chain() noexcept {
  std::array<u16, kMaxMenuDepth> up{};
  usize n = 0;
  for (u16 id = current_; id < pages_.size() && n < up.size(); id = pages_[id].parent()) {
    bool seen = false;
    for (usize k = 0; k < n && !seen; ++k)
      seen = up[k] == id;
    if (seen)
      break;
    up[n++] = id;
  }
  stack_.clear();
  while (n > 0)
    stack_.push_back(up[--n]);
}

void MenuSystem::set_open(bool o) noexcept {
  open_ = o;
  select_held_ = false;
  select_used_as_mod_ = false;
  if (!open_) {
    stop_edit();
    // the keyboard counts as one of the menu's pages: it goes with the menu, and comes back with it
    if (ui::osk().active())
      ui::osk().suspend(true);
    // it reopens on the same page, unless that has no parent: then at the top
    if (const MenuPage* p = page(current_); !p || p->parent() == kNoMenuPage)
      current_ = 0;
    rebuild_chain();
    return;
  }
  ui::osk().suspend(false);
  if (current_ >= pages_.size())
    current_ = 0;
  rebuild_chain();
  if (auto* p = page(current_)) {
    if (p->on_enter)
      p->on_enter();
    ensure_valid_cursor(*p);
  }
}

void MenuSystem::link_page(u16 page_id, u16 parent) noexcept {
  if (MenuPage* p = page(page_id)) {
    p->set_parent(parent);
    p->linked = true;
  }
}

void MenuSystem::goto_page(u16 page_id) noexcept {
  if (page_id >= pages_.size())
    return;
  stop_edit();
  ui::osk().close();
  MenuPage& target = pages_[page_id];
  // a page no row opens takes the one it's opened from as its parent (not the top, nor a page it
  // is already above)
  bool above = false;
  for (const u16 id : stack_)
    above = above || id == page_id;
  if (!target.linked && page_id != root_page() && !above)
    target.set_parent(current_);
  current_ = page_id;
  rebuild_chain();
  if (target.on_enter)
    target.on_enter();
  ensure_valid_cursor(target);
}

void MenuSystem::show_item(usize index) noexcept {
  if (MenuPage* p = page(current_); p && index < p->items.size()) {
    p->cursor = index;
    update_scroll(*p);
  }
}

void MenuSystem::refresh_page(u16 page_id) noexcept {
  if (auto* p = page(page_id))
    ensure_valid_cursor(*p);
}

void MenuSystem::start_edit(MenuEditFn fn, std::string_view hint, bool alone) noexcept {
  edit_fn_ = fn;
  edit_page_ = current_;
  const MenuPage* p = page(current_);
  edit_row_ = p ? p->cursor : 0;
  edit_hint_ = hint;
  edit_alone_ = alone;
}

void MenuSystem::stop_edit() noexcept {
  edit_fn_ = {};
  edit_hint_ = {};
  edit_alone_ = false;
}

void MenuSystem::start_edit(MenuEditFn fn) noexcept {
  const MenuPage* p = page(current_page());
  if (p && p->cursor < p->items.size()) {
    const MenuItem& it = p->items[p->cursor];
    start_edit(fn, it.edit_hint, it.edit_alone);
  } else {
    start_edit(fn, {}, false);
  }
}

// Moves the cursor by one to the next item that can be chosen, wrapping round. On rows of buttons
// the cursor stays in its column.
void MenuSystem::move_cursor(int delta) noexcept {
  MenuPage* p = page(current_page());
  if (!p || p->items.empty())
    return;
  const usize list_end = list_end_of(*p);
  if (list_end == 0)
    return;
  const isize n = static_cast<isize>(list_end);
  isize idx = static_cast<isize>(p->cursor);
  u8 column = 0;
  bool from_button_row = false;
  if (p->cursor < list_end)
    if (const auto* b = std::get_if<ButtonsData>(&p->items[p->cursor].data)) {
      column = b->part;
      from_button_row = b->n_parts > 1;
    }
  for (isize step = 0; step < n; ++step) {
    idx = (idx + delta + n) % n;
    MenuItem& it = p->items[static_cast<usize>(idx)];
    if (!is_selectable(it))
      continue;
    if (auto* b = std::get_if<ButtonsData>(&it.data); b && b->n_parts > 1) {
      if (!from_button_row || b->first_part)
        b->part = 0;
      else
        b->part = column < b->n_parts ? column : static_cast<u8>(b->n_parts - 1);
    }
    break;
  }
  p->cursor = static_cast<usize>(idx);
  update_scroll(*p);
}

void MenuSystem::adjust_item(int delta, bool big) noexcept {
  MenuPage* p = page(current_page());
  if (!p || p->cursor >= p->items.size())
    return;
  // run from a copy, as activate_item(): a setter that builds its page again overwrites the item
  MenuItem it = p->items[p->cursor];
  std::visit(Overloaded{
                 [delta](ToggleData& t) noexcept {
                   // d-left sets false, d-right sets true, whatever the box shows (the setter always runs)
                   if (t.has_binding()) {
                     t.write(delta > 0);
                     t.on_change();
                   }
                 },
                 [delta, big](IntRangeData& ir) noexcept {
                   if (!ir.ptr)
                     return;
                   const i32 step = ir.step > 0 ? ir.step : 1;
                   const i32 mult = big ? (ir.big_step > 1 ? ir.big_step : kNumberBigStep) : 1;
                   const i32 cur = *ir.ptr;
                   const i32 lo = ir.min_val;
                   const i32 hi = std::max(lo, ir.max_val);
                   i32 v = stepped_number(cur, delta * step * mult, lo, hi, true);
                   if (!ir.wrap && !big)
                     v = std::clamp(cur + delta * step, lo, hi);
                   if (v != cur) {
                     *ir.ptr = v;
                     ir.on_change();
                   }
                 },
                 [delta, big](NumberData& nd) noexcept {
                   if (!nd.get || !nd.set)
                     return;
                   const i32 cur = nd.get();
                   if (cur == kNumUnknown)
                     return;
                   const i32 max = nd.max ? nd.max() : kNumUnknown;
                   const bool has_max = nd.max && max != kNumUnknown;
                   nd.set(stepped_number(cur, big ? delta * kNumberBigStep : delta, nd.min_val,
                                         has_max ? max : INT32_MAX, has_max));
                 },
                 [delta](ChoiceData& ch) noexcept {
                   if (!ch.has_binding() || ch.options.empty())
                     return;
                   const i32 cur = ch.read_index();
                   const i32 n = static_cast<i32>(ch.options.size());
                   // unknown: start at the first
                   const i32 next = cur < 0 ? 0 : ((cur + delta) % n + n) % n;
                   ch.write_index(next);
                   ch.on_change();
                 },
                 [delta, big](DynamicValueData& dv) noexcept {
                   if (dv.on_change)
                     dv.on_change(big ? delta * kNumberBigStep : delta);
                 },
                 [](auto&) noexcept {},
             },
             it.data);
}

void MenuSystem::activate_item() noexcept {
  MenuPage* p = page(current_page());
  if (!p || p->cursor >= p->items.size())
    return;
  // run from a copy: a handler that builds its page again overwrites the item (and its closure)
  MenuItem it = p->items[p->cursor];
  std::visit(Overloaded{
                 [this](const SubmenuData& sm) noexcept { goto_page(sm.target_page); },
                 [](ToggleData& t) noexcept {
                   if (t.has_binding()) {
                     t.write(!t.read());
                     t.on_change();
                   }
                 },
                 [](IntRangeData& ir) noexcept {
                   if (ir.on_fill)
                     ir.on_fill();
                 },
                 [](NumberData& nd) noexcept {
                   if (nd.fill)
                     nd.fill();
                 },
                 [this](const ChoiceData&) noexcept { adjust_item(1, false); },
                 [](const DynamicValueData& dv) noexcept { dv.on_activate(); },
                 [](const ActionData& act) noexcept { act.fn(); },
                 [](const ButtonsData& b) noexcept {
                   if (b.press)
                     b.press(b.part < b.n_parts ? b.part : 0);
                 },
                 [this](const BackData&) noexcept { go_back(); },
                 [](const BindData& bd) noexcept {
                   if (bd.cmd < Command::Count)
                     binds().start_record(bd.cmd);
                 },
                 [](const auto&) noexcept {},
             },
             it.data);
}

namespace {

// The log: what a switch or checkbox is now, or the action taken (unless it posted a notice
// itself). `it` is a copy taken before the change (the page may be rebuilt by it).
void log_item(const MenuItem& it, u32 notices_before) noexcept {
  const bool logged_itself = render::notice_count() != notices_before;
  const bool not_logged = it.log_label.data() != nullptr && it.log_label.empty();
  if (logged_itself || it.label.empty() || not_logged)
    return;
  const auto name = expand_tr<128>(it.log_label.data() != nullptr ? it.log_label : it.label);
  std::visit(Overloaded{
                 [&](const ToggleData& t) noexcept {
                   if (!t.has_binding())
                     return;
                   const FixedString<32> value(tr(t.read() ? "on" : "off"));
                   render::post_noticef("%s %s", name.c_str(), value.c_str());
                 },
                 [&](const ChoiceData& ch) noexcept {
                   const i32 idx = ch.has_binding() ? ch.read_index() : -1;
                   if (idx < 0 || static_cast<usize>(idx) >= ch.options.size())
                     return;
                   const FixedString<64> value(tr(ch.options[static_cast<usize>(idx)]));
                   render::post_noticef("%s: %s", name.c_str(), value.c_str());
                 },
                 [&](const ActionData& a) noexcept {
                   if (a.fn)
                     render::post_noticef("%s", name.c_str());
                 },
                 [](const auto&) noexcept {},
             },
             it.data);
}

}  // namespace

// Numbers aren't logged (scrolling would fill the log); the rest is, as commands are.
void MenuSystem::change(int delta, bool big) noexcept {
  MenuPage* p = page(current_page());
  if (!p || p->cursor >= p->items.size())
    return;
  const MenuItem before = p->items[p->cursor];
  const u32 notices = render::notice_count();
  adjust_item(delta, big);
  if (!is_number(before))
    log_item(before, notices);
}

void MenuSystem::activate() noexcept {
  MenuPage* p = page(current_page());
  if (!p || p->cursor >= p->items.size())
    return;
  const MenuItem before = p->items[p->cursor];
  const u32 notices = render::notice_count();
  activate_item();
  log_item(before, notices);
}

void MenuSystem::go_back() noexcept {
  if (edit_fn_) {
    stop_edit();
    return;
  }
  const MenuPage* p = page(current_);
  if (p && p->parent() < pages_.size()) {
    current_ = p->parent();
    rebuild_chain();
    ensure_valid_cursor(pages_[current_]);
  } else {
    set_open(false);
  }
}

void MenuSystem::open_alone(u16 page_id) noexcept {
  if (page_id >= pages_.size())
    return;
  stop_edit();
  ui::osk().close();
  pages_[page_id].set_parent(kNoMenuPage);  // B or return closes the menu
  pages_[page_id].linked = true;
  current_ = page_id;
  set_open(true);
}

void MenuSystem::open_chain(std::span<const u16> chain) noexcept {
  if (chain.empty() || chain.back() >= pages_.size())
    return;
  if (!open_) {  // where it was (as the open command opens it), then the page
    open_ = true;
    select_held_ = false;
    select_used_as_mod_ = false;
    ui::osk().suspend(false);
    if (current_ >= pages_.size())
      current_ = 0;
  }
  goto_page(chain.back());
}

void MenuSystem::handle_binds(BindManager& bm, u32 held, u32 pressed) noexcept {
  if (!open_)
    return;
  input_held_ = held != 0;
  if (bm.is_recording()) {
    (void)bm.record_frame(held, pressed);
    return;
  }
  if (edit_fn_) {
    // the cursor gone from the row (the page changed under it) ends it
    const MenuPage* ep = page(current_);
    const MenuEditFn fn = edit_fn_;  // from a copy: it may start another edit, which overwrites it
    if (current_ != edit_page_ || !ep || ep->cursor != edit_row_ || bm.triggered(Command::MenuReturn) ||
        bm.triggered(Command::MenuBack) || !fn(held, pressed, pressed)) {
      stop_edit();
    }
    return;
  }
  if (bm.triggered(Command::MenuReturn) || bm.triggered(Command::MenuBack)) {
    go_back();
    return;
  }

  MenuPage* p = page(current_page());
  if (!p || p->items.empty())
    return;
  if (p->cursor >= p->items.size())
    p->cursor = p->items.size() - 1;
  MenuItem* it = &p->items[p->cursor];

  // A page of text: the page moves, the cursor stays on return.
  if (p->scroll_text) {
    if (bm.repeated(Command::MenuUp)) {
      p->scroll = p->scroll > 0 ? p->scroll - 1 : 0;
      update_scroll(*p);
    } else if (bm.repeated(Command::MenuDown)) {
      ++p->scroll;
      update_scroll(*p);
    } else if (bm.triggered(Command::MenuSelect)) {
      activate();
    }
    return;
  }

  // Numbers (and value rows with on_change): select held makes left/right go by 10, so their own
  // select (fill) happens when it's let go, and only if left/right weren't used meanwhile.
  const auto* dv = std::get_if<DynamicValueData>(&it->data);
  const bool on_number = is_number(*it) || (dv && dv->on_change && !dv->activate_on_press);
  if (on_number) {
    const bool sel_down = bm.held(Command::MenuSelect, held);
    if (bm.triggered(Command::MenuSelect)) {
      select_held_ = true;
      select_used_as_mod_ = false;
    }
    if (sel_down && (bm.repeated(Command::MenuLeft) || bm.repeated(Command::MenuRight))) {
      select_used_as_mod_ = true;
      change(bm.repeated(Command::MenuLeft) ? -1 : 1, true);
      return;
    }
    if (!sel_down && select_held_) {
      select_held_ = false;
      if (!select_used_as_mod_)
        activate();
      return;
    }
    if (bm.triggered(Command::MenuSelect))
      return;  // just pressed: wait for it to be let go
  } else {
    select_held_ = false;
    select_used_as_mod_ = false;
  }

  auto* parts = std::get_if<ButtonsData>(&it->data);
  const bool has_parts = parts && parts->n_parts > 1;
  // on_move and press run from copies (as activate_item()): one that builds the page again
  // overwrites the item, so neither it nor parts is used after them
  const auto on_move = it->on_move;
  if (bm.repeated(Command::MenuUp)) {
    if (!on_move || !on_move(-1))
      move_cursor(-1);
  } else if (bm.repeated(Command::MenuDown)) {
    if (!on_move || !on_move(1))
      move_cursor(1);
  } else if (has_parts && bm.repeated(Command::MenuLeft)) {
    parts->part = parts->part > 0 ? static_cast<u8>(parts->part - 1) : u8{0};
  } else if (has_parts && bm.repeated(Command::MenuRight)) {
    parts->part = parts->part + 1 < parts->n_parts ? static_cast<u8>(parts->part + 1)
                                                   : static_cast<u8>(parts->n_parts - 1);
  } else if (bm.repeated(Command::MenuLeft)) {
    change(-1, false);
  } else if (bm.repeated(Command::MenuRight)) {
    change(1, false);
  } else if (parts && parts->press &&
             (bm.triggered(Command::MenuSelect) ||
              (parts->press_repeat && bm.repeated(Command::MenuSelect)))) {
    const auto press = parts->press;
    press(parts->part < parts->n_parts ? parts->part : 0);
  } else if (bm.triggered(Command::MenuSelect)) {
    activate();
  }
}

void MenuSystem::render(render::TextPanel& out, i32 scale) noexcept {
  // the render thread's notices, shown from the game's thread (each frame, the menu open or not)
  if (const char* later = render::scene_depth_take_notice())
    render::post_notice(later);
  // measured every 30 frames, and the window kept round the cursor each frame (the
  // rows that fit change with the size, the breadcrumb or the hint)
  if (MenuPage* p = open_ ? page(current_) : nullptr) {
    ++measured_age_;
    update_scroll(*p);
  }
  render_rows(out, scale);
  render::gpu::translate_ui_words(out);
  out.translated = lang_table().count() > 0;
  log_menu(out.visible ? &out : nullptr);
}

void MenuSystem::render_rows(render::TextPanel& out, i32 scale) const noexcept {
  out.clear();
  if (!open_ || pages_.empty())
    return;

  const u16 pid = current_page();
  if (pid >= pages_.size())
    return;
  const MenuPage& p = pages_[pid];

  out.visible = true;
  out.is_menu = true;
  out.edit_alone = edit_alone_;
  out.x = 24;
  out.y = 24;
  out.scale_units = core_settings().menu_scale;
  out.menu_opacity = core_settings().menu_opacity;

  const auto& bm = binds();
  out.bind_select = bm.bind(Command::MenuSelect);
  out.bind_return = bm.bind(Command::MenuReturn);
  out.bind_menu = bm.bind(Command::MenuOpen);

  // The hint: the bind recorder's, the edit's, a page of text's, or the selected item's.
  std::string_view hint;
  if (bm.is_recording())
    hint = bm.record_hint();
  else if (edit_fn_ && !edit_hint_.empty())
    hint = edit_hint_;
  else if (p.scroll_text)
    hint = "d-up/down: scroll   L: return";
  else if (p.cursor < p.items.size())
    hint = default_hint_for(p.items[p.cursor]);
  const auto hint_text = expand_tr<256>(hint);

  // While editing alone, out of the way of what's being moved: the menu's own title and the hint.
  if (edit_alone_) {
    const auto title = tr(p.title);
    out.set_crumb(title);
    out.title_rows = 1;
    out.set_row_meta(0, render::RowKind::Title, 0, false, title);
    out.set_row_meta(1, render::RowKind::Gap, 0, false, {});
    out.rows = 3;
    out.cols = std::min(std::max(title.size(), kItemCol + hint_text.size()), kGfxCols);
    out.has_any_hint = true;
    out.hint_rows = 1;
    out.set_hint(hint_text.view());
    return;
  }

  const Measured& me = measured(p);
  const auto [list_end, pinned, end, scroll_count, visible] = compute_scroll_layout(p);

  // Breadcrumb: root > ... > this menu, wrapped after a " >" to the panel's width.
  FixedString<192> crumb;
  for (usize k = 0; k < me.title_rows && k < me.crumb.size(); ++k) {
    if (k > 0)
      crumb.push_back('\n');
    crumb.append(me.crumb[k].view());
  }
  out.set_crumb(crumb.view());
  out.title_rows = static_cast<u8>(me.title_rows);
  out.set_row_meta(0, render::RowKind::Title, 0, false, crumb.view());
  out.set_row_meta(1, render::RowKind::Gap, 0, false, {});

  // The hint rows are kept only in a menu where some item has a hint.
  out.has_any_hint = me.hint_w > 0 || !hint_text.empty();
  out.hint_rows = static_cast<u8>(out.has_any_hint ? me.hint_rows : 0);
  copy_to_array(out.inner_widest, p.inner_widest);
  out.inner_indent = p.inner_indent;

  usize row = 2;
  auto emit_item = [&](usize i) {
    if (row >= render::kPanelRows)
      return;
    const MenuItem& it = p.items[i];
    const bool sel = (i == p.cursor) && is_selectable(it);
    const auto lbl = expand_tr<128>(it.label);

    auto& rm = out.row_meta[row];
    rm.icon = effective_icon(it);
    rm.gfx_icon = it.gfx_icon;
    rm.grid = it.grid;
    rm.squeeze_from = it.squeeze_from;

    std::visit(
        Overloaded{
            [&](const HeadingData&) noexcept {
              out.set_row_meta(row, render::RowKind::Heading, 0, false, lbl.view());
            },
            [&](const LabelData& ld) noexcept {
              if (lbl.empty()) {
                out.set_row_meta(row, render::RowKind::Gap, 0, false, {});
              } else {
                out.set_row_meta(row, render::RowKind::Line, it.indent, false, lbl.view());
                out.row_meta[row].plain = ld.plain;
              }
            },
            [&](const SubmenuData&) noexcept {
              out.set_row_meta(row, render::RowKind::Submenu, it.indent, sel, lbl.view(), ">");
            },
            [&](const ToggleData& t) noexcept {
              if (!t.has_binding()) {
                out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view());
                return;
              }
              const bool on = t.read();
              FixedString<96> val;
              if (t.text) {
                auto vs = val.sink();
                t.text(vs);
              }
              out.set_row_meta(row, on ? render::RowKind::ToggleOn : render::RowKind::ToggleOff,
                               it.indent, sel, lbl.view(), val.view());
            },
            [&](const IntRangeData& ir) noexcept {
              if (!ir.ptr) {
                out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view());
                return;
              }
              FixedString<40> num;
              auto sink = num.sink();
              format_int_value(ir, *ir.ptr, sink);
              if (!ir.format)  // "< v > / max"
                append_max(num, ir.max_val);
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view(), num.view());
              out.row_meta[row].is_choice = true;
              if (!ir.format) {  // the value column keeps room for its maximum
                FixedString<24> w;
                w.cat(ir.max_val);
                copy_to_array(out.row_meta[row].widest, w.view());
              }
            },
            [&](const NumberData& nd) noexcept {
              FixedString<40> num;
              const i32 v = nd.get ? nd.get() : kNumUnknown;
              if (v == kNumUnknown) {
                num.append("-");
              } else if (nd.format) {
                auto sink = num.sink();
                nd.format(v, sink);
              } else {
                num.cat(v);
              }
              // "/ max" only for a plain number whose maximum is known
              if (const i32 max = nd.max ? nd.max() : kNumUnknown;
                  nd.max && max != kNumUnknown && v != kNumUnknown && !nd.format)
                append_max(num, max);
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view(), num.view());
              out.row_meta[row].is_choice = true;
              if (const i32 max = nd.max ? nd.max() : kNumUnknown; max != kNumUnknown && v != kNumUnknown && !nd.format) {
                FixedString<24> w;
                w.cat(max);
                copy_to_array(out.row_meta[row].widest, w.view());
              }
            },
            [&](const BindData& bd) noexcept {
              if (bd.cmd >= Command::Count) {
                out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view());
                return;
              }
              FixedString<64> btxt =
                  bm.is_recording(bd.cmd) ? bm.record_text() : format_bind(bm.bind(bd.cmd));
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view(), btxt.view());
              out.row_meta[row].is_choice = true;  // "< bind >"
            },
            [&](const ChoiceData& ch) noexcept {
              std::string_view val = "-";  // unknown
              if (ch.has_binding() && !ch.options.empty()) {
                const i32 idx = ch.read_index();
                if (idx >= 0 && static_cast<usize>(idx) < ch.options.size())
                  val = tr(ch.options[static_cast<usize>(idx)]);
              }
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view(), val);
              out.row_meta[row].is_choice = true;
              std::string_view longest;
              for (const auto opt : ch.options)
                longest = tr(opt).size() > longest.size() ? tr(opt) : longest;
              copy_to_array(out.row_meta[row].widest, longest);
            },
            [&](const DynamicValueData& dv) noexcept {
              FixedString<128> val;
              if (dv.format) {
                auto sink = val.sink();
                dv.format(sink);
              }
              const auto kind = dv.selectable ? render::RowKind::Item : render::RowKind::Line;
              if (lbl.empty()) {
                // No label: the value is the row's whole text.
                out.set_row_meta(row, kind, it.indent, sel, val.view());
                out.row_meta[row].plain = dv.plain;
                return;
              }
              out.set_row_meta(row, kind, it.indent, sel, lbl.view(), val.view());
              out.row_meta[row].plain = dv.plain;
            },
            [&](const ButtonsData& b) noexcept {
              FixedString<128> line;
              if (b.text) {
                auto sink = line.sink();
                b.text(sink);
              } else {
                line.assign(lbl.view());
              }
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, line.view());
            },
            [&](const BackData&) noexcept {
              out.set_row_meta(row, render::RowKind::Back, it.indent, sel, lbl.view());
            },
            [&](const ActionData& a) noexcept {
              FixedString<96> val;
              if (a.text) {
                auto sink = val.sink();
                a.text(sink);
              }
              out.set_row_meta(row, render::RowKind::Item, it.indent, sel, lbl.view(), val.view());
            },
        },
        it.data);
    // Only part of the line shows the cursor while selected.
    const auto* dv = std::get_if<DynamicValueData>(&it.data);
    i16 start = 0;
    i16 len = 0;
    if (sel && ((it.cursor && it.cursor(it, start, len)) || (dv && dv->cursor && dv->cursor(start, len)))) {
      rm.cursor_start = start;
      rm.cursor_len = len;
    }
    ++row;
  };

  // The pinned rows, then the ones that scroll: a heading never ends them (with nothing of its
  // group under it, its row stays empty).
  for (usize i = 0; i < pinned && i < end; ++i)
    emit_item(i);
  out.scroll_first = static_cast<i32>(row);
  usize shown = 0;
  for (usize k = 0; k < visible; ++k) {
    const usize i = pinned + p.scroll + k;
    if (i >= end)
      break;
    if (k + 1 == visible && i + 1 < end && is_heading(p.items[i])) {
      out.set_row_meta(row++, render::RowKind::Line, 0, false, {});
      ++shown;
      break;
    }
    emit_item(i);
    ++shown;
  }
  out.scroll_visible = static_cast<i32>(std::min(scroll_count, visible));
  out.scroll_total = static_cast<i32>(scroll_count);
  out.scroll_top = static_cast<i32>(p.scroll);

  // The list inside: its bar over the part of its rows on screen.
  if (p.inner_rows > 0) {
    i32 from = -1;
    i32 to = -1;
    for (usize k = 0; k < pinned + shown; ++k) {
      const usize i = k < pinned ? k : pinned + p.scroll + (k - pinned);
      if (static_cast<i32>(i) >= p.inner_first && static_cast<i32>(i) < p.inner_first + p.inner_rows) {
        from = from < 0 ? static_cast<i32>(k) : from;
        to = static_cast<i32>(k);
      }
    }
    if (from >= 0) {
      out.inner_first = 2 + from;
      out.inner_visible = to - from + 1;
      out.inner_total = p.inner_items;
      out.inner_top = p.inner_top;
    }
  }

  for (usize i = end; i < list_end; ++i)
    emit_item(i);

  if (list_end < p.items.size() && row < render::kPanelRows) {
    out.set_row_meta(row++, render::RowKind::Gap, 0, false, {});
    for (usize i = list_end; i < p.items.size(); ++i)
      emit_item(i);
  }

  out.rows = row;
  if (!hint_text.empty() || bm.is_recording())
    out.set_hint(hint_text.view());
  // the width in cells: the breadcrumb, the widest item, the widest hint (the game's style keeps
  // the box at least 0.7 of it)
  usize width = std::max(me.items_w, kItemCol + me.hint_w);
  for (usize k = 0; k < me.title_rows && k < me.crumb.size(); ++k)
    width = std::max(width, me.crumb[k].size());
  out.cols = std::min(width, kGfxCols);
}

}  // namespace gz::app
