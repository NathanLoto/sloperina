#include "render/gpu/gpu_context.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

#include "core/string.hpp"
#include "platform/buttons.hpp"
#include "platform/time.hpp"
#include "render/gpu/ui_text.hpp"

// The menu in the game's style: the menu's rows are
// first set on gz's grid of cells as gz's menu sets them (an item's line, its checkbox, icon, picture and
// value as characters), then each row is drawn by what it is: taller rows, the breadcrumb in the game's
// gold over its ornament line, headings with a rule, values right-aligned in a column between chevrons,
// the hint's buttons as the game's glyphs, the controls at the foot, and the game's options cursor.
namespace gz::render::gpu {

using namespace gz::render::theme;  // the UI palette (this file only)

namespace {

// --- gz's grid ------------------------------------------------------------------------------------

constexpr int kCols = 64;  // gz's grid
constexpr int kGridRows = 40;
constexpr f32 kCellW = 8.0f;  // font pixels
constexpr int kItemCol = 2;   // the items', the hint's and the controls' first cell
constexpr int kItemIndentCol = kItemCol + 2;
constexpr int kPictureCells = 3;

enum Kind : u8 { kText, kTitle, kGap, kHeading, kItem, kLine, kHint, kSkip, kKinds };

// each kind of row: its height and its text's (ascent plus descent), in font pixels
struct RowFp {
  f32 height, text;
};
constexpr std::array<RowFp, kKinds> kRowFp = {{{10, 9}, {15, 11}, {7, 0}, {13, 8}, {13, 9}, {11, 8.5f}, {11, 8.5f}, {0, 0}}};

enum Style : u8 { kNormal, kSelected, kTitleStyle, kDim, kFaint, kStyles };
struct StyleDef {
  u32 rgb;
  FontFace face;
};
constexpr std::array<StyleDef, kStyles> kStyleDefs = {{{0xECE8DEu, FontFace::Regular},
                                                       {0xFFFFFFu, FontFace::Bold},
                                                       {0xF5D685u, FontFace::Bold},
                                                       {0x969187u, FontFace::Regular},
                                                       {0x5A5752u, FontFace::Regular}}};
constexpr u32 kBandLightRgb = 0xFFF4DCu;

constexpr u8 kCheckOff = 0x01, kCheckOn = 0x02, kWideRest = 0x03, kPicture = 0x0E, kFiller = 0x7F;

constexpr f32 kTitleGapFp = 11.0f;
constexpr f32 kMenuPadFp = 9.0f;
constexpr f32 kBoxPadX = 14.0f, kBoxPadY = 12.0f;
constexpr f32 kMenuEdgeY = kBoxPadY - kMenuPadFp;
constexpr f32 kGuideFp = 12.0f;
constexpr f32 kLineInGap = 0.42f;
constexpr f32 kRowUnitFp = 13.0f;
constexpr f32 kHeadingDrop = 0.65f;
constexpr f32 kSelectOver = 4.5f;
constexpr f32 kScrollW = 4.5f;
constexpr f32 kThumbW = 0.55f;
constexpr f32 kIndentEm = 0.5f;
constexpr f32 kSqueeze = 0.7f;
constexpr f32 kGlyphEm = 1.75f;
constexpr i32 kMenuXPermille = 20, kMenuYPermille = 40;

struct GRow {
  u8 kind = kText;
  bool opens = false;  // an item that opens a menu: its line ends " >"
  bool grid = false;   // a character a cell
  u8 levels = 0;       // under a heading 1, under an item too 2
  u8 squeeze_from = 0;
  GamePic pic = GamePic::None;
  std::array<char, kCols> ch{};
  std::array<u8, kCols> st{};
  std::array<char, 24> shown{}, widest{};
};

enum Align : u8 { kFlow = 0, kColumnLeft = 1, kColumnRight = 2 };

struct Grid {
  std::array<GRow, kGridRows> rows{};
  std::array<std::array<u8, kCols>, kGridRows> align{};
  int n = 0, cols = 0;
  int scroll_row = 0, scroll_rows = 0, scroll_items = 0, scroll_top = 0;
  int inner_row = 0, inner_rows = 0, inner_items = 0, inner_top = 0;
  std::string_view hint, inner_widest;
  int inner_indent = 0;
  std::array<u32, 3> binds{};
};

constinit Grid g_grid{};
constinit Grid g_old_grid{};

bool is_text(u8 c) noexcept { return c >= 0x20 && c < 0x7F; }

void put(GRow& r, int col, std::string_view s, u8 style) noexcept {
  for (usize i = 0; i < s.size() && col + static_cast<int>(i) < kCols; ++i) {
    if (col + static_cast<int>(i) < 0)
      continue;
    r.ch[static_cast<usize>(col) + i] = s[i];
    r.st[static_cast<usize>(col) + i] = style;
  }
}

bool wide_icon(u8 k) noexcept { return k == gfx_icon::kFolder || (k >= gfx_icon::kFolderAdd && k <= gfx_icon::kSaveAdd); }

// The labels of a run of items line up round the game's pictures of items: each
// starts as far in as the run's pictures push the labels after them, less its own
bool lines_up(const RowMeta& rm) noexcept {
  const bool item = rm.kind == RowKind::Item || rm.kind == RowKind::Submenu || rm.kind == RowKind::ToggleOn ||
                    rm.kind == RowKind::ToggleOff;
  return item && rm.gfx_icon == 0 && !rm.grid && rm.label[0] != '\0';
}
bool is_text_row(const RowMeta& rm) noexcept {
  return rm.kind == RowKind::Heading || rm.kind == RowKind::Line || rm.kind == RowKind::Normal ||
         rm.kind == RowKind::Gap;
}
int picture_lead(const RowMeta& rm) noexcept { return rm.icon != GamePic::None ? kPictureCells : 0; }

int label_pad(const TextPanel& panel, usize row) noexcept {
  const RowMeta& rm = panel.row_meta[row];
  if (!lines_up(rm))
    return 0;
  int most = picture_lead(rm);
  const isize rows = static_cast<isize>(std::min(panel.rows, kPanelRows));
  for (int dir = -1; dir <= 1; dir += 2) {
    for (isize i = static_cast<isize>(row) + dir; i >= 2 && i < rows; i += dir) {
      const RowMeta& o = panel.row_meta[static_cast<usize>(i)];
      if (is_text_row(o) || o.indent != rm.indent)
        break;
      if (lines_up(o) && picture_lead(o) > most)
        most = picture_lead(o);
    }
  }
  return most - picture_lead(rm);
}

// One of the menu's rows on gz's grid, as gz's menu writes it.
void set_item(const TextPanel& panel, usize row, GRow& g) noexcept {
  const RowMeta& rm = panel.row_meta[row];
  const std::string_view label(rm.label.data());
  const std::string_view value(rm.value.data());
  g.grid = rm.grid;
  const bool text_kind = rm.kind == RowKind::Heading || rm.kind == RowKind::Line || rm.kind == RowKind::Normal ||
                         rm.kind == RowKind::Gap;
  // lines of text stay on gz's cells, unless set as the items under a heading are
  g.levels = (text_kind && !rm.shifted) || rm.indent == 0 ? 0 : rm.indent > 1 ? 2 : 1;
  const int col = kItemCol + rm.indent * 2 + label_pad(panel, row);
  if (rm.squeeze_from)
    g.squeeze_from = static_cast<u8>(col + rm.squeeze_from);
  std::array<char, 128> line{};
  usize n = 0;
  const auto add = [&](std::string_view s) noexcept {
    for (const char c : s)
      if (n < line.size())
        line[n++] = c;
  };
  if (rm.gfx_icon != 0) {  // gz's icon before the whole line, two cells for a folder or a floppy
    const char icon[3] = {static_cast<char>(rm.gfx_icon), static_cast<char>(kWideRest), ' '};
    const char narrow[2] = {static_cast<char>(rm.gfx_icon), ' '};
    add(wide_icon(rm.gfx_icon) ? std::string_view(icon, 3) : std::string_view(narrow, 2));
  }
  const bool toggle = rm.kind == RowKind::ToggleOn || rm.kind == RowKind::ToggleOff;
  // a tool's panel (the placer's) shows a switch as a line: its box, a space and its label
  const bool box_line = toggle && !panel.is_menu;
  if (toggle) {
    const char box[3] = {static_cast<char>(rm.kind == RowKind::ToggleOn ? kCheckOn : kCheckOff),
                         static_cast<char>(kWideRest), ' '};
    add({box, box_line ? 3u : 2u});
  }
  const usize label_at = n;
  if (rm.icon != GamePic::None) {  // the game's picture of the item before its label
    g.pic = rm.icon;
    const char pic[3] = {static_cast<char>(kPicture), '\x81', ' '};
    add({pic, 3});
  }
  add(label);
  if (rm.kind == RowKind::Submenu) {
    add(" >");
    g.opens = true;
  } else if (toggle && !value.empty()) {
    while (n - label_at < 13)
      add(" ");
    add(" ");
    add(value);
  } else if ((rm.kind == RowKind::Item || rm.kind == RowKind::Line) && rm.is_choice && !value.empty()) {
    const usize k = value.find(kValueAfter);
    const std::string_view shown = k == std::string_view::npos ? value : sv_slice(value, 0, k);
    add("  < ");
    add(shown);
    add(" >");
    if (k != std::string_view::npos) {
      add(" ");
      add(sv_slice(value, k + 1));
    }
    copy_to_array(g.shown, shown);
    copy_to_array(g.widest, std::string_view(rm.widest.data()));
  } else if (!value.empty() && !label.empty()) {
    add("  ");
    add(value);
  }
  const std::string_view text(line.data(), n);
  const bool text_row = rm.kind == RowKind::Heading || rm.kind == RowKind::Line || rm.kind == RowKind::Normal;
  u8 style = rm.selected ? kSelected : text_row && !rm.plain ? kDim : kNormal;
  const int start = rm.cursor_start;  // in the whole line, its icon's cells included
  const bool part = rm.selected && start >= 0 && rm.cursor_len > 0 && start < static_cast<int>(n);
  put(g, col, text, part ? static_cast<u8>(kNormal) : style);
  if (part) {  // only part of the line shows the cursor
    const usize len = std::min(n - static_cast<usize>(start), static_cast<usize>(rm.cursor_len));
    put(g, col + start, sv_slice(text, static_cast<usize>(start), len), kSelected);
  }
  g.kind = rm.kind == RowKind::Heading                                           ? kHeading
           : rm.kind == RowKind::Gap                                              ? kGap
           : rm.kind == RowKind::Line || rm.kind == RowKind::Normal || box_line ? kLine
                                                                                  : kItem;
  if (g.kind == kGap && n > 0)
    g.kind = kLine;
}

void get_menu_position(MenuPosition position, i32& x, i32& y) noexcept {
  switch (position) {
    case MenuPosition::UnderDPad:   x =  35; y = 345; break;
    case MenuPosition::UnderItem:   x = 965; y = 345; break;
    case MenuPosition::TopLeft:     x =  20; y =  40; break;
    case MenuPosition::TopRight:    x = 980; y =  40; break;
    case MenuPosition::BottomLeft:  x =  20; y = 960; break;
    case MenuPosition::BottomRight: x = 980; y = 960; break;
    default:                        x = 500; y = 500; break;
  }
}

// The numbers that form columns, by their first cell.
bool is_numeric_run(const char* s, int n) noexcept {
  bool digit = false;
  for (int i = 0; i < n; ++i) {
    const char c = s[i];
    if (c >= '0' && c <= '9')
      digit = true;
    else if (c != '.' && c != ',' && c != '-' && c != '+' && c != ':' && c != '%' && c != '/' && c != 'x')
      return false;
  }
  return digit;
}

int run_end_of(const GRow& r, int c, int cols) noexcept;
int word_end(const char* ch, int c, int end) noexcept {
  while (c < end && ch[c] != ' ')
    ++c;
  return c;
}

void plan_numbers(Grid& g) noexcept {
  struct Num {
    u8 row, start, end;
  };
  static constinit std::array<Num, kGridRows * kCols / 2> nums{};
  std::array<u8, kCols + 1> starting{};
  std::array<i8, kCols + 1> end_start{};
  end_start.fill(-1);
  usize n = 0;
  for (int row = 0; row < g.n; ++row) {
    const GRow& r = g.rows[static_cast<usize>(row)];
    for (int c = 0; c < g.cols;) {
      if (!is_text(static_cast<u8>(r.ch[static_cast<usize>(c)])) || r.ch[static_cast<usize>(c)] == ' ') {
        ++c;
        continue;
      }
      const int end = run_end_of(r, c, g.cols);
      while (c < end) {
        const int we = word_end(r.ch.data(), c, end);
        g.align[static_cast<usize>(row)][static_cast<usize>(c)] = kFlow;
        if (is_numeric_run(r.ch.data() + c, we - c) && n < nums.size()) {
          nums[n++] = Num{static_cast<u8>(row), static_cast<u8>(c), static_cast<u8>(we)};
          starting[static_cast<usize>(c)] += starting[static_cast<usize>(c)] < 255;
          i8& es = end_start[static_cast<usize>(we)];
          es = es == -1 ? static_cast<i8>(c) : es == c ? es : static_cast<i8>(-2);
        }
        c = we < end ? we + 1 : we;
      }
    }
  }
  for (usize i = 0; i < n; ++i)
    g.align[nums[i].row][nums[i].start] = end_start[nums[i].end] == -2   ? kColumnRight
                                          : starting[nums[i].start] > 1 ? kColumnLeft
                                                                         : kFlow;
}

// The menu's TextPanel as gz's grid: the breadcrumb's rows, a gap, the list's rows, a gap and the hint's.
void build_grid(const TextPanel& panel, Grid& g) noexcept {
  for (GRow& r : g.rows)
    r = GRow{};
  g.n = g.cols = 0;
  g.scroll_row = g.scroll_rows = g.scroll_items = g.scroll_top = 0;
  g.inner_row = g.inner_rows = g.inner_items = g.inner_top = 0;
  g.hint = std::string_view(panel.hint.data());
  g.binds[0] = panel.bind_select;
  g.binds[1] = panel.bind_return;
  g.binds[2] = panel.bind_menu;
  const std::string_view crumb(panel.crumb.data());
  const std::string_view title = !crumb.empty() ? crumb : std::string_view(panel.row_meta[0].label.data());
  int width = 0;
  for (usize at = 0; at <= title.size() && g.n < 3;) {
    const usize nl = title.find('\n', at);
    const std::string_view line = sv_slice(title, at, nl == std::string_view::npos ? title.size() - at : nl - at);
    GRow& r = g.rows[static_cast<usize>(g.n++)];
    r.kind = kTitle;
    put(r, 0, line, kTitleStyle);
    width = std::max(width, static_cast<int>(line.size()));
    if (nl == std::string_view::npos)
      break;
    at = nl + 1;
  }
  const int first_item = g.n + 1;
  g.rows[static_cast<usize>(g.n++)].kind = kGap;
  if (panel.edit_alone) {
    GRow& r = g.rows[static_cast<usize>(g.n++)];
    r.kind = kHint;
    put(r, kItemCol, g.hint, kDim);
    g.cols = std::min(static_cast<int>(panel.cols) > 0 ? static_cast<int>(panel.cols) : width, kCols);
    return;
  }
  for (usize row = 2; row < panel.rows && row < kPanelRows && g.n < kGridRows - 5; ++row)
    set_item(panel, row, g.rows[static_cast<usize>(g.n++)]);
  // the hint's rows: a gap and as many as the menu's longest hint takes (left out where there's none)
  const bool hints = panel.has_any_hint;
  g.rows[static_cast<usize>(g.n++)].kind = hints ? kGap : kSkip;
  const int hint_rows = panel.hint_rows > 0 ? panel.hint_rows : 1;
  for (int k = 0; k < hint_rows && g.n < kGridRows; ++k)
    g.rows[static_cast<usize>(g.n++)].kind = hints ? kHint : kSkip;
  // gz's width: the menu's own (its widest line and hint), and what's on the grid (a tool's panel)
  g.cols = panel.is_menu ? static_cast<int>(std::min(static_cast<usize>(kCols), panel.cols)) : 0;
  for (int row = 0; row < g.n; ++row)
    for (int c = kCols - 1; c >= g.cols; --c)
      if (g.rows[static_cast<usize>(row)].ch[static_cast<usize>(c)] && g.rows[static_cast<usize>(row)].ch[static_cast<usize>(c)] != ' ') {
        g.cols = c + 1;
        break;
      }
  if (panel.scroll_visible > 0) {
    g.scroll_row = first_item + panel.scroll_first - 2;
    g.scroll_rows = panel.scroll_visible;
    g.scroll_items = panel.scroll_total;
    g.scroll_top = panel.scroll_top;
  }
  if (panel.inner_visible > 0 && panel.inner_first >= 2) {
    g.inner_row = first_item + panel.inner_first - 2;
    g.inner_rows = panel.inner_visible;
    g.inner_items = panel.inner_total;
    g.inner_top = panel.inner_top;
  }
  g.inner_widest = std::string_view(panel.inner_widest.data());
  g.inner_indent = panel.inner_indent;
}

// --- the drawing's state ---------------------------------------------------------------------------

constinit f32 fp_px = 3.0f;  // screen pixels per font pixel
constinit i32 g_scale = 48;  // gz's scale: 16 a screen pixel per font pixel
constinit f32 gpu_x = 0.0f, gpu_y = 0.0f;
constinit f32 gpu_fade = 1.0f;
constinit int style_force = -1;  // while a row is drawn as it was or will be (its text's change)

int cell_x(int col) noexcept { return (static_cast<int>(kCellW) + col * static_cast<int>(kCellW)) * g_scale / kScaleOne; }

int style_of(const GRow& r, int col) noexcept {
  const int style = r.st[static_cast<usize>(col)] < kStyles ? static_cast<int>(r.st[static_cast<usize>(col)]) : static_cast<int>(kNormal);
  return style_force >= 0 && (style == kNormal || style == kSelected) ? style_force : style;
}

int run_end_of(const GRow& r, int c, int cols) noexcept {
  const int style = style_of(r, c);
  while (c < cols && is_text(static_cast<u8>(r.ch[static_cast<usize>(c)])) && style_of(r, c) == style &&
         !(r.ch[static_cast<usize>(c)] == ' ' &&
           (c + 1 >= cols || r.ch[static_cast<usize>(c) + 1] == ' ' || !r.ch[static_cast<usize>(c) + 1])))
    ++c;
  return c;
}

GpuColor colour(u32 rgb, f32 a = 1.0f) noexcept { return rgb_to_gpu(rgb, a * gpu_fade); }

f32 cap_height(FontFace face, i32 em) noexcept {
  const auto* h = game_font_glyph(face, 'H', em);
  return h && h->h > 0 ? static_cast<f32>(-h->yoff) : static_cast<f32>(em) * 0.66f;
}

f32 measure(FontFace face, i32 em, std::string_view s) noexcept { return measure_text(s, face, em); }

// a horizontal band from x0 to x1 that fades in over `in` of it and out over `out`
void faded_strip(f32 x0, f32 x1, f32 y, f32 h, f32 in, f32 out, u32 rgb, f32 alpha) noexcept {
  const f32 w = x1 - x0;
  if (w <= 0.0f || h <= 0.0f)
    return;
  const std::array<f32, 4> stops = {0.0f, in, 1.0f - out, 1.0f};
  for (int k = 0; k < 3; ++k) {
    const f32 a0 = k == 0 ? 0.0f : alpha, a1 = k == 2 ? 0.0f : alpha;
    const f32 xa = x0 + stops[k] * w, xb = x0 + stops[k + 1] * w;
    push_rect_alphas(xa, y, xb - xa, h, rgb, {a0, a1, a0, a1});
  }
}

// --- a menu row -------------------------------------------------------------------------------------

struct MRow {
  const GRow* g = nullptr;
  const std::array<u8, kCols>* align = nullptr;  // its numbers' alignment (plan_numbers), if it's a grid row
  int row = 0, cols = 0, kind = 0;
  f32 h = 0.0f;      // the row's height (pixels); gpu_x / gpu_y are its top-left
  f32 right = 0.0f;  // the content's right edge, from gpu_x
  i32 em = 0, baseline = 0;
  int switch_from = 0;
  f32 switch_shift = 0.0f;
  int indent_from = 0;
  f32 indent_shift = 0.0f;
  int box_from = 0;
  f32 box_shift = 0.0f;
  int opens_at = -1;
  int crumb_end = 0, last_title_row = -1;
  bool grid = false;
  int squeeze_from = 0;
  f32 value_right = 0.0f;
  int first_text = -1, last_text = -1, first_sel = -1, last_sel = -1;
};

f32 col_x(const MRow& r, int col) noexcept {
  f32 squeeze = 0.0f;
  if (r.squeeze_from > 0 && col > r.squeeze_from)
    squeeze = static_cast<f32>(cell_x(col) - cell_x(r.squeeze_from)) * (1.0f - kSqueeze);
  return static_cast<f32>(cell_x(col)) - squeeze + (col >= r.indent_from ? r.indent_shift : 0.0f) +
         (col >= r.box_from ? r.box_shift : 0.0f) + (col >= r.switch_from ? r.switch_shift : 0.0f);
}

const char* row_ch(const MRow& r) noexcept { return r.g->ch.data(); }

// the hint's buttons, drawn as the game's button glyphs
struct ButtonWord {
  std::string_view word;
  u32 glyph, other;
};
constexpr auto kButtons = std::to_array<ButtonWord>({
    {"L/R", glyph::kBtnL, glyph::kBtnR},      {"ZL/ZR", glyph::kBtnZL, glyph::kBtnZR},
    {"d-left/right", glyph::kDpadLeftRight, 0}, {"d-l/r", glyph::kDpadLeftRight, 0},
    {"d-up/down", glyph::kDpadUpDown, 0},       {"d-u/d", glyph::kDpadUpDown, 0},
    {"d-left", glyph::kDpadLeft, 0},            {"d-right", glyph::kDpadRight, 0},
    {"d-up", glyph::kDpadUp, 0},                {"d-down", glyph::kDpadDown, 0},
    {"d-pad", glyph::kDpad, 0},                 {"L3", glyph::kLStickPress, 0},
    {"R3", glyph::kRStickPress, 0},             {"ZL", glyph::kBtnZL, 0},
    {"ZR", glyph::kBtnZR, 0},                   {"L", glyph::kBtnL, 0},
    {"R", glyph::kBtnR, 0},                     {"A", glyph::kBtnA, 0},
    {"B", glyph::kBtnB, 0},                     {"X", glyph::kBtnX, 0},
    {"Y", glyph::kBtnY, 0},                     {"plus", glyph::kPlus, 0},
    {"minus", glyph::kMinus, 0},                {"rs-down", glyph::kRStickDown, 0},
    {"ls-down", glyph::kLStickDown, 0},         {"rs-up", glyph::kRStick, 0},
    {"rs-left", glyph::kRStick, 0},             {"rs-right", glyph::kRStick, 0},
    {"ls-up", glyph::kLStick, 0},               {"ls-left", glyph::kLStick, 0},
    {"ls-right", glyph::kLStick, 0},            {"LS", glyph::kLStick, 0},
    {"RS", glyph::kRStick, 0},
});

// the button the word (less an opening bracket and a closing ':', ',', ')' or '.') names: its glyph, 0
// if none (*other: a second one, as in "L/R"); *pre and *post: the characters around it
u32 button_in(const char* w, int n, int* pre, int* post, u32* other) noexcept {
  *pre = n > 0 && w[0] == '(';
  *post = 0;
  while (n - *post > *pre && (w[n - 1 - *post] == ':' || w[n - 1 - *post] == ',' || w[n - 1 - *post] == ')' ||
                              w[n - 1 - *post] == '.'))
    ++*post;
  const int len = n - *pre - *post;
  const std::string_view word(w + *pre, static_cast<usize>(std::max(0, len)));
  for (const ButtonWord& b : kButtons) {
    if (b.word == word) {
      // a single letter in a translation is a button only as "L:" or "(L": "A" or "Y" may be a word there
      const bool colon = *post > 0 && w[n - *post] == ':';
      if (len == 1 && ui_translated() && !colon && !*pre)
        return 0;
      *other = b.other;
      return b.glyph;
    }
  }
  return 0;
}

i32 glyph_em(i32 em) noexcept { return static_cast<i32>(static_cast<f32>(em) * kGlyphEm); }

// where the row's checkboxes, chevrons and symbols are centred, above the baseline: the capitals' middle
f32 icon_mid(const MRow& r) noexcept { return cap_height(r.kind == kTitle ? FontFace::Bold : FontFace::Regular, r.em) / 2.0f; }

// a button glyph with its left edge at x, centred on the text's middle; returns its width
f32 button_glyph(const MRow& r, u32 cp, f32 x, bool draw, u32 rgb) noexcept {
  const i32 gem = glyph_em(r.em);
  const auto* g = game_font_glyph(FontFace::Glyphs, cp, gem);
  if (!g)
    return 0.0f;
  if (draw) {
    const int mid = r.baseline - static_cast<int>(icon_mid(r) + 0.5f);
    const int base = mid - (g->yoff + g->h / 2);
    push_glyph(FontFace::Glyphs, cp, gem, gpu_x + x - static_cast<f32>(g->xoff), gpu_y + static_cast<f32>(base),
               colour(rgb));
  }
  return static_cast<f32>(g->w);
}

FontFace face_at(const MRow& r, int col, int style) noexcept {
  if (r.kind == kTitle)
    return r.row == r.last_title_row && col >= r.crumb_end ? FontFace::Bold : FontFace::Regular;
  return kStyleDefs[style].face;
}

u32 colour_at(const MRow& r, int col, int style) noexcept {
  if (r.kind == kTitle && !(r.row == r.last_title_row && col >= r.crumb_end))
    return kCrumbRgb;
  return kStyleDefs[style].rgb;
}

void chevron(int dir, f32 h, f32 x, f32 y, GpuColor col) noexcept { draw_gz_chevron(dir, h, x, y, col); }
enum { kRight, kLeft, kUp, kDown };

void draw_run(const MRow& r, const char* s, int n, FontFace face, f32 x, u32 rgb) noexcept {
  push_run(gpu_x + static_cast<f32>(static_cast<i32>(x * 64.0f)) / 64.0f, gpu_y + static_cast<f32>(r.baseline),
           std::string_view(s, static_cast<usize>(n)), face, r.em, colour(rgb));
}

// one word (w, n characters; at cell c of the row) at x: as text, a chevron or a button glyph; returns its
// width
f32 text_word(const MRow& r, const char* w, int n, int c, int style, f32 x, bool draw) noexcept {
  const FontFace face = face_at(r, c, style);
  const u32 rgb = colour_at(r, c, style);
  const f32 chev = static_cast<f32>(r.em) * 0.62f;
  if (n == 1 && (w[0] == '<' || w[0] == '>') && (r.kind == kTitle || (r.kind == kItem && c >= r.switch_from))) {
    const f32 cw = chev * 0.56f;
    if (draw)
      chevron(w[0] == '<' ? kLeft : kRight, chev, gpu_x + x + cw / 2.0f,
              gpu_y + static_cast<f32>(r.baseline) - icon_mid(r),
              colour(r.kind == kTitle ? kStyleDefs[kDim].rgb : rgb));
    return cw;
  }
  int pre = 0, post = 0;
  u32 other = 0, glyph = 0;
  if (r.kind == kHint) {
    glyph = button_in(w, n, &pre, &post, &other);
  } else if ((r.kind == kItem || r.kind == kLine) && !r.grid) {
    // a button named in a label, "(R + d-up)", or a value that is one, "< L >"
    glyph = button_in(w, n, &pre, &post, &other);
    bool closes = false;
    for (int i = n - post; i < n; ++i)
      closes |= w[i] == ')';
    if (!pre && !closes && c < r.switch_from)
      glyph = 0;
  }
  if (glyph) {
    f32 width = 0.0f;
    if (pre) {
      if (draw)
        draw_run(r, w, pre, face, x, rgb);
      width += measure(face, r.em, std::string_view(w, static_cast<usize>(pre))) + static_cast<f32>(r.em) * 0.08f;
    }
    width += button_glyph(r, glyph, x + width, draw, kStyleDefs[kNormal].rgb);
    if (other) {
      if (draw)
        draw_run(r, "/", 1, face, x + width, rgb);
      width += measure(face, r.em, "/");
      width += button_glyph(r, other, x + width, draw, kStyleDefs[kNormal].rgb);
    }
    const bool colon = post > 0 && w[n - post] == ':';  // a ':' after a button is the glyph's to say
    const int shown = post - colon;
    if (colon) {
      if (draw && shown > 0)
        draw_run(r, w + n - post + 1, shown, face, x + width, rgb);
      width += shown > 0 ? measure(face, r.em, std::string_view(w + n - post + 1, static_cast<usize>(shown))) : 0.0f;
    } else if (post) {
      if (draw)
        draw_run(r, w + n - post, post, face, x + width, rgb);
      width += measure(face, r.em, std::string_view(w + n - post, static_cast<usize>(post)));
    }
    return width;
  }
  if (draw)
    draw_run(r, w, n, face, x, rgb);
  return measure(face, r.em, std::string_view(w, static_cast<usize>(n)));
}

f32 menu_word(const MRow& r, int c, int n, int style, f32 x, bool draw) noexcept {
  return text_word(r, row_ch(r) + c, n, c, style, x, draw);
}

// The game's picture of an item, the part of it its picture covers fitted into a max_w x max_h box centred
// on (cx, cy); drawn a few times a fraction of a pixel apart, each at 1/k of what's under it (their average).
constexpr f32 kHeartBoxX0 = 0.04f, kHeartBoxY0 = 0.06f;
void draw_picture(GamePic pic, f32 cx, f32 cy, f32 max_w, f32 max_h) noexcept {
  const bool shared = pic == GamePic::Heart && game_pic_ready(GamePic::Heart);
  const i32 slot = game_image_icon_slot(pic);
  if (!shared && (slot < 0 || slot >= kIconAtlasSlots || !icon_is_uploaded(slot)))
    return;
  std::array<f32, 4> box = {kHeartBoxX0, kHeartBoxY0, 1.0f - kHeartBoxX0, 1.0f - kHeartBoxY0};
  f32 aspect = 300.0f / 267.0f;  // the heart's own (an icon's are square)
  if (!shared) {
    box = game_image_icon_box(pic);
    aspect = 1.0f;
  }
  const f32 bw = (box[2] - box[0]) * aspect, bh = box[3] - box[1];
  const f32 k_size = std::min(max_h / bh, max_w / bw);
  const f32 w = bw * k_size, h = bh * k_size;
  const f32 x = static_cast<f32>(static_cast<i32>(cx - w / 2.0f + 0.5f));
  const f32 y = static_cast<f32>(static_cast<i32>(cy - h / 2.0f + 0.5f));
  const int taps = shared ? 4 : 2;
  int k = 1;
  for (int j = 0; j < taps; ++j) {
    for (int i = 0; i < taps; ++i, ++k) {
      const f32 dx = (static_cast<f32>(i) + 0.5f) / static_cast<f32>(taps) - 0.5f;
      const f32 dy = (static_cast<f32>(j) + 0.5f) / static_cast<f32>(taps) - 0.5f;
      const GpuColor c{1.0f, 1.0f, 1.0f, gpu_fade / static_cast<f32>(k)};
      if (shared) {
        push_game_pic(GamePic::Heart, x + dx, y + dy, w, h, box, c);
        continue;
      }
      Quad q = make_quad(x + dx, y + dy, w, h, c);
      const i32 sc = slot % kIconAtlasCols, sr = slot / kIconAtlasCols;
      q.u0 = (static_cast<f32>(sc) + box[0]) / static_cast<f32>(kIconAtlasCols);
      q.v0 = (static_cast<f32>(sr) + box[1]) / static_cast<f32>(kIconAtlasRows);
      q.u1 = (static_cast<f32>(sc) + box[2]) / static_cast<f32>(kIconAtlasCols);
      q.v1 = (static_cast<f32>(sr) + box[3]) / static_cast<f32>(kIconAtlasRows);
      q.textured = true;
      q.tex_slot = 1;
      push_quad(q);
    }
  }
}

int checkbox_size(const MRow& r) noexcept { return static_cast<int>(static_cast<f32>(r.em) * 0.8f + 0.5f); }

// an icon cell (or two) at left: a checkbox, a chevron, a cross, the gear, or gz's art as a shape
void menu_icon(const MRow& r, u8 k, f32 left, int cells, int style) noexcept {
  const f32 width = static_cast<f32>(cells) * kCellW * static_cast<f32>(g_scale) / kScaleOne;
  const f32 mid = static_cast<f32>(r.baseline) - icon_mid(r);
  const u32 rgb = kStyleDefs[style].rgb;
  const f32 em = static_cast<f32>(r.em);
  if (k == kCheckOff || k == kCheckOn) {
    const int size = checkbox_size(r);
    draw_gz_checkbox(gpu_x + left + width - static_cast<f32>(size) - em * 0.4f,
                     gpu_y + mid - static_cast<f32>(size) / 2.0f, size, k == kCheckOn, colour(rgb));
    return;
  }
  const f32 cx = gpu_x + left + width / 2.0f, cy = gpu_y + mid;
  const int dir = k == gfx_icon::kUp     ? kUp
                  : k == gfx_icon::kDown ? kDown
                  : k == gfx_icon::kLeft ? kLeft
                  : k == gfx_icon::kRight ? kRight
                                          : -1;
  if (dir >= 0) {
    chevron(dir, em * 0.62f, cx, cy, colour(rgb));
    return;
  }
  if (k == gfx_icon::kRemove || k == gfx_icon::kAdd) {
    const int size = static_cast<int>(em * 0.5f + 0.5f);
    draw_gz_cross(k == gfx_icon::kAdd, size, cx, cy, colour(rgb));
    return;
  }
  if (k == gfx_icon::kWrench) {  // the game's gear, as big as the text's capitals
    draw_gz_centred_glyph(glyph::kGear, static_cast<i32>(em * 1.25f), cx, cy, colour(rgb));
    return;
  }
  const int h = static_cast<int>(10.0f * fp_px + 0.5f);
  draw_gz_boxed_icon(k, gpu_x + left, gpu_y + mid - static_cast<f32>(h) / 2.0f, static_cast<f32>(static_cast<int>(width + 0.5f)),
                     static_cast<f32>(h), colour(rgb));
}

// where the selected part of the last row measured is drawn (menu_cells)
constinit f32 sel_lo = 0.0f, sel_hi = 0.0f;
void note_selected(int style, f32 x0, f32 x1) noexcept {
  if (style == kSelected) {
    sel_lo = std::min(sel_lo, x0);
    sel_hi = std::max(sel_hi, x1);
  }
}

constexpr f32 kCursorLineFp = 1.6f;  // the cursor's line's thickness

// the row's cells [from, cols) as drawn (or only measured); returns the right end of what's there
f32 menu_cells(const MRow& r, int from, bool draw) noexcept {
  const char* ch = row_ch(r);
  const bool flow = r.kind == kHint || r.kind == kTitle;  // runs follow each other, not their cells
  f32 pen = -1.0f, end = 0.0f;
  const auto* space = game_font_glyph(FontFace::Regular, ' ', r.em);
  const f32 space_w = space ? static_cast<f32>(space->advance64) / 64.0f : static_cast<f32>(r.em) * 0.25f;
  for (int c = from; c < r.cols;) {
    const u8 k = static_cast<u8>(ch[c]);
    const int style = style_of(*r.g, c);
    if (!k || k == ' ' || k == kWideRest || k == kFiller || c == r.opens_at) {
      ++c;
      continue;
    }
    if (k == kPicture) {  // the game's picture of the item: two cells
      const f32 left = col_x(r, c), width = 2.0f * kCellW * fp_px;
      const f32 max_h = r.h - kCursorLineFp * fp_px - fp_px;
      if (draw)
        draw_picture(r.g->pic, gpu_x + left + width / 2.0f, gpu_y + r.h / 2.0f, width - fp_px, max_h);
      note_selected(style, left, left + width);
      end = pen = left + width;
      c += 2;
      continue;
    }
    if (!is_text(k)) {
      const int cells = c + 1 < r.cols && static_cast<u8>(ch[c + 1]) == kWideRest ? 2 : 1;
      f32 left = col_x(r, c);
      const f32 width = static_cast<f32>(cells) * kCellW * fp_px;
      // after an item's value, an icon follows it
      if (!r.grid && pen >= 0.0f && r.kind == kItem && c > r.switch_from)
        left = pen + static_cast<f32>(r.em) * 0.5f;
      if (draw)
        menu_icon(r, k, left, cells, style);
      if (k == kCheckOff || k == kCheckOn) {  // the box itself, as menu_icon draws it
        const f32 size = static_cast<f32>(checkbox_size(r));
        note_selected(style, left + width - size - static_cast<f32>(r.em) * 0.4f,
                      left + width - static_cast<f32>(r.em) * 0.4f);
      } else {
        note_selected(style, left, left + width);
      }
      end = pen = left + width;
      c += cells;
      continue;
    }
    if (r.grid && k == '<') {
      int close = c + 1;
      bool same_style = true;
      while (close < r.cols && close - c <= 8 && ch[close] != '>') {
        same_style &= style_of(*r.g, close) == style;
        ++close;
      }
      if (close < r.cols && ch[close] == '>' && same_style && style_of(*r.g, close) == style) {
        int ts = c + 1, te = close;
        while (ts < te && ch[ts] == ' ')
          ++ts;
        while (te > ts && ch[te - 1] == ' ')
          --te;
        if (ts < te) {  // "< type >": '<' and '>' at their cells, the type centred between
          const f32 lx = col_x(r, c);
          const f32 lw = menu_word(r, c, 1, style, lx, draw);
          const f32 rx = col_x(r, close);
          const f32 rw = menu_word(r, close, 1, style, rx, draw);
          const f32 tw = menu_word(r, ts, te - ts, style, 0.0f, false);
          const f32 tx = lx + lw + ((rx - (lx + lw)) - tw) / 2.0f;
          menu_word(r, ts, te - ts, style, tx, draw);
          note_selected(style, lx, rx + rw);
          end = pen = rx + rw;
          c = close + 1;
          continue;
        }
      }
    }
    if (r.grid) {  // each word at its cell; digits and a cursor's word a character a cell
      int we = c;
      bool hex = true, mixed = false;
      for (; we < r.cols && is_text(static_cast<u8>(ch[we])) && ch[we] != ' '; ++we) {
        const u8 q = static_cast<u8>(ch[we]);
        hex &= (q >= '0' && q <= '9') || (q >= 'a' && q <= 'f') || (q >= 'A' && q <= 'F') || q == 'x';
        mixed |= style_of(*r.g, we) != style;
      }
      if (hex || mixed) {
        for (int i = c; i < we; ++i) {
          const int st = style_of(*r.g, i);
          const FontFace f = face_at(r, i, st);
          const auto* g = game_font_glyph(f, static_cast<u8>(ch[i]), r.em);
          if (draw && g)
            draw_run(r, ch + i, 1, f, col_x(r, i) + (kCellW * fp_px - static_cast<f32>(g->advance64) / 64.0f) / 2.0f,
                     colour_at(r, i, st));
        }
        for (int i = c; i < we; ++i)
          note_selected(style_of(*r.g, i), col_x(r, i), col_x(r, i + 1));
        end = pen = col_x(r, we);
      } else {
        // multi-word phrases keep together with their spaces; single characters a space apart (the
        // keyboard's keys) and '<' / '>' stay on their cells
        const f32 x = col_x(r, c);
        f32 px = x;
        int pe = we;
        for (;;) {
          px += menu_word(r, c, pe - c, style, px, draw);
          if (pe + 1 >= r.cols || ch[pe] != ' ' || style_of(*r.g, pe) != style)
            break;
          const int next = pe + 1;
          const u8 nq = static_cast<u8>(ch[next]);
          if (!is_text(nq) || nq == ' ' || nq == '<' || nq == '>' || style_of(*r.g, next) != style)
            break;
          int nwe = next;
          bool nhex = true, nmixed = false;
          for (; nwe < r.cols && is_text(static_cast<u8>(ch[nwe])) && ch[nwe] != ' '; ++nwe) {
            const u8 q = static_cast<u8>(ch[nwe]);
            nhex &= (q >= '0' && q <= '9') || (q >= 'a' && q <= 'f') || (q >= 'A' && q <= 'F') || q == 'x';
            nmixed |= style_of(*r.g, nwe) != style;
          }
          // two numbers ("70.57 95.71": a marker's x, y, z) stay on their own cells, as columns
          const auto number = [](const char* w, int n) noexcept {
            bool digit = false;
            for (int i = 0; i < n; ++i) {
              if (w[i] >= '0' && w[i] <= '9')
                digit = true;
              else if (w[i] != '.' && w[i] != '-' && w[i] != '+')
                return false;
            }
            return digit;
          };
          if (nhex || nmixed || (pe - c == 1 && nwe - next == 1) || (number(ch + c, pe - c) && number(ch + next, nwe - next)))
            break;
          px += space_w;
          c = next;
          pe = nwe;
        }
        end = pen = px;
        note_selected(style, x, pen);
        we = pe;
      }
      c = we;
      continue;
    }
    int run = run_end_of(*r.g, c, r.cols);
    if (r.opens_at > c && run > r.opens_at)
      run = r.opens_at;
    if (r.switch_from > c && run > r.switch_from)  // the value starts a run of its own, at its place
      run = r.switch_from;
    f32 x = flow && pen >= 0.0f ? pen + static_cast<f32>(r.em) * 0.9f : col_x(r, c);
    for (int w = c; w < run;) {
      const int we = word_end(ch, w, run);
      if (w != c)
        x = pen + space_w;
      else if (!flow && c < r.switch_from && is_numeric_run(ch + w, we - w) &&
               r.align && (*r.align)[static_cast<usize>(w)] == kColumnRight)
        x = col_x(r, we) - measure(face_at(r, w, style), r.em, std::string_view(ch + w, static_cast<usize>(we - w)));
      pen = x + menu_word(r, w, we - w, style, x, draw);
      note_selected(style, x, pen);
      w = we < run ? we + 1 : we;
    }
    end = pen;
    c = run;
  }
  return end;
}

// The row's type and where its baseline is: its capitals centred in the row, as the game sets a button's
// text (descenders hang below), or a heading's set low in it.
void row_metrics(MRow& r) noexcept {
  const int text_h = static_cast<int>(kRowFp[r.kind].text * fp_px + 0.5f);
  const FontFace face = r.kind == kTitle ? FontFace::Bold : FontFace::Regular;
  r.em = game_font_em_for_height(face, text_h);
  const f32 cap = cap_height(face, r.em);
  const f32 above = (r.h - cap) * (r.kind == kHeading ? kHeadingDrop : 0.5f);
  r.baseline = static_cast<i32>(above + cap + 0.5f);
}

bool row_setup(MRow& r) noexcept {
  const char* ch = row_ch(r);
  row_metrics(r);
  r.switch_from = r.cols;
  r.switch_shift = 0.0f;
  r.opens_at = -1;
  // an item under a heading: gz indents it two cells, about two of the game's letters too many; here it's
  // kIndentEm in from the heading's start, every row of the group moved alike so their columns stay
  r.indent_from = r.cols;
  r.indent_shift = 0.0f;
  r.box_from = r.cols;
  r.box_shift = 0.0f;
  r.squeeze_from = r.grid ? r.g->squeeze_from : 0;
  if (r.g->levels > 0 && !r.grid) {
    const int levels = r.g->levels;
    const int from = kItemCol + (kItemIndentCol - kItemCol) * levels;
    r.indent_from = kItemIndentCol;
    r.indent_shift = static_cast<f32>(r.em) * kIndentEm * static_cast<f32>(levels) - static_cast<f32>(cell_x(from) - cell_x(kItemCol));
  }
  int first_text = -1, last_text = -1, first_sel = -1, last_sel = -1;
  for (int c = 0; c < r.cols; ++c) {
    const u8 k = static_cast<u8>(ch[c]);
    if (!k || k == ' ' || k == kFiller)
      continue;
    if (first_text < 0)
      first_text = c;
    last_text = c;
    if (style_of(*r.g, c) == kSelected) {
      if (first_sel < 0)
        first_sel = c;
      last_sel = c;
    }
  }
  r.first_text = first_text, r.last_text = last_text, r.first_sel = first_sel, r.last_sel = last_sel;
  if (first_text < 0)
    return false;
  if (r.kind == kItem && !r.grid) {
    const u8 first = static_cast<u8>(ch[first_text]);
    if (first == kCheckOff || first == kCheckOn) {
      // the box drawn at the right of its two cells: the row moved left by the room before it, so the box
      // lines up with the labels of the items round it
      r.box_from = first_text;
      r.box_shift = -(2.0f * kCellW * fp_px - static_cast<f32>(checkbox_size(r)) - static_cast<f32>(r.em) * 0.4f);
    }
    if (r.g->opens) {  // its line's " >": a chevron at the right edge instead
      for (int c = r.cols - 1; c > first_text; --c) {
        if (ch[c] == '>') {
          r.opens_at = c;
          break;
        }
        if (ch[c] && ch[c] != ' ' && static_cast<u8>(ch[c]) != kFiller)
          break;
      }
    }
    for (int c = first_text + 2; c < r.cols; ++c) {  // "label < value >": the value right-aligned
      if (ch[c] == '<' && ch[c - 1] == ' ' && (c + 1 >= r.cols || ch[c + 1] == ' ')) {
        r.switch_from = c;
        break;
      }
    }
  }
  return true;
}

// --- the cursor's drawing and motion ------------------------------------------------------------------
// The game's options cursor (OptionBtnThinCursorLine / Glow, 640x173). The line's picture is a distance
// field: a bar whose alpha climbs evenly from kLineFrom pixels in from the picture's edge to full
// kLineRamp further in. The game cuts its line out of it at a level; so does this: the alpha mapped steeply
// round kLineLevel (a crisp outer edge), the picture cut in nine at kLineCut (the middle left out: a crisp
// inner edge), and scaled so the line is kCursorLineFp thick. The glow's picture is a soft bar, from nothing
// kGlowFrom in to full at kGlowFull: cut there, it's a halo from the line out, in the game's blue-white.
constexpr f32 kLineFrom = 30.0f, kLineRamp = 29.0f, kLineLevel = 0.3f, kLineCut = 48.0f;
constexpr f32 kGlowFrom = 14.0f, kGlowFull = 72.0f;
constexpr f32 kCursorGlowFp = 3.5f;

// one of the game's frames: its picture cut in nine, the corners and edges `border` pixels of it (`px`
// screen pixels each), the middle left out, stretched round a w x h box
void picture_frame(GamePic pic, f32 x, f32 y, f32 w, f32 h, f32 border, f32 px, f32 tw, f32 th, GpuColor col,
                   const GpuColor* map) noexcept {
  f32 b = border * px;
  if (2.0f * b > w)
    b = w / 2.0f;
  if (2.0f * b > h)
    b = h / 2.0f;
  const std::array<f32, 4> xs = {x, x + b, x + w - b, x + w}, ys = {y, y + b, y + h - b, y + h};
  const std::array<f32, 4> ss = {0.0f, border / tw, 1.0f - border / tw, 1.0f}, ts = {0.0f, border / th, 1.0f - border / th, 1.0f};
  for (int j = 0; j < 3; ++j) {
    for (int i = 0; i < 3; ++i) {
      if (i == 1 && j == 1)
        continue;
      const std::array<f32, 4> crop = {ss[i], ts[j], ss[i + 1], ts[j + 1]};
      if (map)
        push_game_pic_mapped(pic, xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j], crop, map[0], map[1], col.a);
      else
        push_game_pic(pic, xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j], crop, col);
    }
  }
}

// the cursor round (x0, y0)-(x1, y1) (its line's middle), its line `thin` thinner and its glow `glow_thin`
// smaller, at `alpha`, its glow at `glow`
void cursor_shape(f32 x0, f32 y0, f32 x1, f32 y1, f32 thin, f32 glow_thin, f32 alpha, f32 glow) noexcept {
  const f32 line = kCursorLineFp * fp_px * (1.0f - thin), half = line / 2.0f;
  x0 -= half, y0 -= half, x1 += half, y1 += half;  // its outer edge
  // the glow: its full part from the line's outer edge in, its halo kCursorGlowFp out
  const f32 gpx = kCursorGlowFp * fp_px * (1.0f - glow_thin) / (kGlowFull - kGlowFrom), g = kGlowFull * gpx;
  if (glow > 0.0f && gpx > 0.0f)
    picture_frame(GamePic::CursorGlow, x0 - g, y0 - g, x1 - x0 + 2.0f * g, y1 - y0 + 2.0f * g, kGlowFull, gpx, 640.0f,
                  173.0f, GpuColor{0.80f, 0.87f, 1.0f, 0.5f * glow * alpha * gpu_fade}, nullptr);
  if (line < 0.5f)
    return;
  // the line: kLineLevel's place at its outer edge, the cut `line` in; the alpha climbing over a pixel there
  const f32 level_at = kLineFrom + kLineLevel * kLineRamp, lpx = line / (kLineCut - level_at);
  const f32 l = level_at * lpx, k = kLineRamp * lpx;
  const std::array<GpuColor, 2> map = {{{1.0f, 1.0f, 1.0f, -k * kLineLevel}, {1.0f, 1.0f, 1.0f, k * (1.0f - kLineLevel)}}};
  picture_frame(GamePic::CursorLine, x0 - l, y0 - l, x1 - x0 + 2.0f * l, y1 - y0 + 2.0f * l, kLineCut, lpx, 640.0f,
                173.0f, GpuColor{1.0f, 1.0f, 1.0f, alpha * gpu_fade}, map.data());
}

// The cursor's motion, after the game's options cursor (PaOptionBtnL_00's animations, in frames of 1/60 s).
// On a new item it shows at once and fades in over 4 frames as its line and glow grow from 0.4 and 0.6
// thinner to full and its glow brightens from 0.74 over 8 (Select); the cursor it left fades out over 8
// frames as they thin again over 14 (UnSelect); while it stays it breathes on a 40-frame loop (CursorLoop).
constexpr f32 kFrameMs = 1000.0f / 60.0f;
constexpr f32 kSelectFrames = 8.0f, kUnselectFrames = 14.0f, kLoopFrames = 40.0f;
constexpr f32 kCursorGoneMs = 400.0f;  // not drawn this long: the menu was closed, and its cursor shows at once

struct CursorState {
  bool on = false, whole = false;
  f32 x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
  u64 since = 0;
};
constinit CursorState cursor_now{}, cursor_was{};
constinit u64 cursor_seen = 0;
constinit bool cursor_jump = false;   // the menu changed: the next cursor isn't a move from the last
constinit bool cursor_still = false;  // drawing the menu going out: its cursor as it was

f32 frames_since(u64 then) noexcept { return ticks_to_ms(platform::monotonic_ticks() - then) / kFrameMs; }

bool cursor_pictures() noexcept { return game_pic_ready(GamePic::CursorGlow) && game_pic_ready(GamePic::CursorLine); }

void cursor_at(f32 x0, f32 y0, f32 x1, f32 y1, bool whole) noexcept {
  if (cursor_still) {
    cursor_shape(x0, y0, x1, y1, 0.0f, 0.0f, 1.0f, 1.0f);
    return;
  }
  const u64 now = platform::monotonic_ticks();
  const bool seen = cursor_seen && ticks_to_ms(now - cursor_seen) < kCursorGoneMs;
  const auto far = [](f32 a, f32 b) noexcept { return a - b > 1.0f || b - a > 1.0f; };
  const bool moved = !cursor_now.on || far(x0, cursor_now.x0) || far(y0, cursor_now.y0) || far(x1, cursor_now.x1) ||
                     far(y1, cursor_now.y1);
  if (moved) {
    if (seen && cursor_now.on && !cursor_jump) {  // the one it left goes
      cursor_was = cursor_now;
      cursor_was.since = now;
    } else {
      cursor_was.on = false;
    }
    // a move (or into another menu): from Select's start; the menu just opened: past it, breathing
    const u64 past = static_cast<u64>(kSelectFrames * kFrameMs / 1000.0f * static_cast<f32>(platform::tick_frequency()));
    cursor_now = CursorState{true, whole, x0, y0, x1, y1, seen || cursor_jump ? now : now - past};
  }
  cursor_jump = false;
  cursor_seen = now;
  const f32 f = frames_since(cursor_now.since);
  const f32 alpha = hermite(f, 4.0f, 0.0f, 0.0f, 1.0f, 0.0f);
  const f32 thin = hermite(f, kSelectFrames, 0.4f, 0.0f, 0.0f, 0.0f);
  f32 glow_thin = hermite(f, kSelectFrames, 0.6f, 0.0f, 0.0f, 0.0f);
  f32 glow = hermite(f, kSelectFrames, 0.74f, 0.0724f, 1.0f, -0.0017f);
  if (f >= kSelectFrames) {  // breathing: half a loop out, half back
    f32 l = f - kSelectFrames;
    l -= static_cast<f32>(static_cast<int>(l / kLoopFrames)) * kLoopFrames;
    const f32 k = l < kLoopFrames / 2.0f ? hermite(l, kLoopFrames / 2.0f, 0.0f, 0.0f, 1.0f, 0.0f)
                                          : hermite(l - kLoopFrames / 2.0f, kLoopFrames / 2.0f, 1.0f, 0.0f, 0.0f, 0.0f);
    glow = 1.0f - 0.12f * k;
    glow_thin = -0.125f * k;
  }
  cursor_shape(x0, y0, x1, y1, thin, glow_thin, alpha, glow);
}

// the cursor the menu left, as it goes (UnSelect); after the menu's rows
void cursor_leaving() noexcept {
  if (!cursor_was.on)
    return;
  const f32 f = frames_since(cursor_was.since);
  if (f >= kUnselectFrames) {
    cursor_was.on = false;
    return;
  }
  const f32 alpha = hermite(f, 8.0f, 1.0f, 0.0f, 0.0f, 0.0f);
  const f32 thin = hermite(f, kUnselectFrames, 0.0f, 0.0f, 0.4f, 0.0f);
  const f32 glow_thin = hermite(f, kUnselectFrames, 0.0f, 0.0f, 0.6f, 0.0f);
  cursor_shape(cursor_was.x0, cursor_was.y0, cursor_was.x1, cursor_was.y1, thin, glow_thin, alpha, 1.0f);
}

// the row's text and icons, drawn in style `force` (-1: as they are) at alpha, scaled by s about (ox, oy);
// returns where they end
constexpr f32 kTextGrow = 0.04f;
f32 row_text(const MRow& r, int force, f32 alpha, f32 s, f32 ox, f32 oy) noexcept {
  if (alpha <= 0.0f)
    return 0.0f;
  const f32 fade = gpu_fade;
  gpu_fade *= alpha;
  style_force = force;
  if (s != 1.0f)
    set_quad_scale(s, ox, oy);
  const f32 end = menu_cells(r, 0, true);
  if (r.opens_at >= 0) {
    const int style = style_of(*r.g, r.opens_at);
    const f32 a = style == kSelected ? 1.0f : 0.55f;
    chevron(kRight, static_cast<f32>(r.em) * 0.62f, gpu_x + r.right - static_cast<f32>(r.em) * 0.2f,
            gpu_y + static_cast<f32>(r.baseline) - icon_mid(r), colour(kStyleDefs[style].rgb, a));
  }
  if (s != 1.0f)
    set_quad_scale(1.0f, 0.0f, 0.0f);
  style_force = -1;
  gpu_fade = fade;
  return end;
}

void menu_row(MRow& r) noexcept {
  if (!row_setup(r))
    return;
  const int first_text = r.first_text, last_text = r.last_text, first_sel = r.first_sel, last_sel = r.last_sel;
  if (r.kind == kItem && r.switch_from < r.cols) {
    // the value right-aligned: at the menu's value column, else at the right edge
    const f32 natural = menu_cells(r, r.switch_from, false);
    const bool column = r.value_right > 0.0f;
    const f32 shift = (column ? r.value_right : r.right) - natural;
    r.switch_shift = column || shift > 0.0f ? shift : 0.0f;
  }
  // the selection: round the whole item, else its selected part; the game's own options cursor
  if (first_sel >= 0) {
    sel_lo = 1e9f, sel_hi = -1e9f;
    menu_cells(r, 0, false);
    if (sel_hi < sel_lo)
      sel_lo = col_x(r, first_sel), sel_hi = col_x(r, last_sel + 1);
  }
  if (first_sel >= 0 && cursor_pictures()) {
    const bool whole = first_sel == first_text && last_sel == last_text;
    // the line's middle runs on the row's edges, and round what's selected with the same room left and
    // right as the row leaves above and below its capitals inside the line
    const f32 line = kCursorLineFp * fp_px;
    f32 room = (r.h - line - cap_height(FontFace::Regular, r.em)) / 2.0f;
    room = std::max(fp_px, room);
    const f32 half = line / 2.0f;
    const f32 x0 = gpu_x + sel_lo - room - half, x1 = gpu_x + (whole ? r.right : sel_hi) + room + half;
    cursor_at(x0, gpu_y, x1, gpu_y + r.h, whole);
  } else if (first_sel >= 0) {
    const bool whole = first_sel == first_text && last_sel == last_text;
    const f32 from = whole ? static_cast<f32>(cell_x(1)) - 6.0f * fp_px : sel_lo - 3.0f * fp_px;
    const f32 to = whole ? r.right + 10.0f * fp_px : sel_hi + 3.0f * fp_px;
    const f32 y = gpu_y, h = r.h;
    const f32 line = fp_px * 0.5f < 1.0f ? 1.0f : static_cast<f32>(static_cast<int>(fp_px * 0.5f + 0.5f));
    faded_strip(gpu_x + from, gpu_x + to, y, h, whole ? 0.08f : 0.25f, whole ? 0.4f : 0.25f, kBandLightRgb, 0.16f * gpu_fade);
    faded_strip(gpu_x + from, gpu_x + to, y, line, whole ? 0.08f : 0.25f, whole ? 0.4f : 0.25f, kBandLightRgb,
                0.45f * gpu_fade);
    faded_strip(gpu_x + from, gpu_x + to, y + h - line, line, whole ? 0.08f : 0.25f, whole ? 0.4f : 0.25f,
                kBandLightRgb, 0.45f * gpu_fade);
  }
  // the item's text as the cursor comes (or goes): its new look fading in as it grows from 1 - kTextGrow
  // to full, the old one fading out (Select's and UnSelect's timing)
  f32 end = 0.0f, f_in = -1.0f, f_out = -1.0f;
  const bool whole_sel = first_sel >= 0 && first_sel == first_text && last_sel == last_text;
  const auto near = [](f32 a, f32 b) noexcept { return a - b < 1.0f && b - a < 1.0f; };
  if (!cursor_still && whole_sel && cursor_now.on && cursor_now.whole && near(gpu_y, cursor_now.y0))
    f_in = frames_since(cursor_now.since);
  else if (!cursor_still && first_sel < 0 && cursor_was.on && cursor_was.whole && near(gpu_y, cursor_was.y0))
    f_out = frames_since(cursor_was.since);
  const f32 ox = gpu_x + col_x(r, first_text), oy = gpu_y + r.h / 2.0f;
  if (f_in >= 0.0f && f_in < kSelectFrames) {
    const f32 a = hermite(f_in, 4.0f, 0.0f, 0.0f, 1.0f, 0.0f);
    row_text(r, kNormal, 1.0f - a, 1.0f, ox, oy);
    end = row_text(r, -1, a, hermite(f_in, kSelectFrames, 1.0f - kTextGrow, 0.0f, 1.0f, 0.0f), ox, oy);
  } else if (f_out >= 0.0f && f_out < kSelectFrames) {
    const f32 a = hermite(f_out, kSelectFrames, 1.0f, 0.0f, 0.0f, 0.0f);
    end = row_text(r, -1, 1.0f - a, 1.0f, ox, oy);
    row_text(r, kSelected, a, hermite(f_out, kSelectFrames, 1.0f, 0.0f, 1.0f - kTextGrow, 0.0f), ox, oy);
  } else {
    end = row_text(r, -1, 1.0f, 1.0f, ox, oy);
  }
  if (r.kind == kHeading && end + static_cast<f32>(r.em) * 0.6f < r.right) {  // a rule from the heading on
    const f32 line = fp_px * 0.5f < 1.0f ? 1.0f : static_cast<f32>(static_cast<int>(fp_px * 0.5f + 0.5f));
    const f32 y = gpu_y + static_cast<f32>(r.baseline) - static_cast<f32>(r.em) * 0.3f;
    faded_strip(gpu_x + end + static_cast<f32>(r.em) * 0.6f, gpu_x + r.right + 8.0f * fp_px, y, line, 0.02f, 0.6f,
                kBandLightRgb, 0.24f * gpu_fade);
  }
}

// --- the hint, wrapped by its own type ---------------------------------------------------------------

constexpr int kHintLines = 8;
struct HintLine {
  int from, to;
  f32 indent;
};
constinit std::array<HintLine, kHintLines> hint_at{};
constinit int hint_count = 0;

// the words of s[from, to) from x, drawn or only measured (2+ spaces between words: a wider gap)
f32 hint_words(const MRow& r, std::string_view s, int from, int to, f32 x, bool draw) noexcept {
  const auto* space = game_font_glyph(FontFace::Regular, ' ', r.em);
  const f32 sp = space ? static_cast<f32>(space->advance64) / 64.0f : static_cast<f32>(r.em) * 0.25f;
  bool first = true;
  for (int i = from; i < to;) {
    int spaces = 0;
    for (; i < to && s[static_cast<usize>(i)] == ' '; ++i)
      ++spaces;
    if (i >= to)
      break;
    int e = i;
    while (e < to && s[static_cast<usize>(e)] != ' ')
      ++e;
    if (!first)
      x += spaces >= 2 ? static_cast<f32>(r.em) * 0.9f : sp;
    x += text_word(r, s.data() + i, e - i, 0, kDim, x, draw);
    first = false;
    i = e;
  }
  return x;
}

// the hint broken into lines `width` wide: at its own line ends, else between words; a line's indent is
// kept on the lines it wraps to
void wrap_hint(const MRow& r, std::string_view s, f32 width) noexcept {
  const auto* space = game_font_glyph(FontFace::Regular, ' ', r.em);
  const f32 sp = space ? static_cast<f32>(space->advance64) / 64.0f : static_cast<f32>(r.em) * 0.25f;
  const int len = static_cast<int>(s.size());
  hint_count = 0;
  for (int i = 0; i <= len && hint_count < kHintLines;) {
    int end = i;
    while (end < len && s[static_cast<usize>(end)] != '\n')
      ++end;
    int indent = 0;
    while (i + indent < end && s[static_cast<usize>(i + indent)] == ' ')
      ++indent;
    int start = i + indent;
    do {
      int best = start;
      for (int we = start; we < end;) {  // as many words as fit
        while (we < end && s[static_cast<usize>(we)] == ' ')
          ++we;
        while (we < end && s[static_cast<usize>(we)] != ' ')
          ++we;
        if (best > start && hint_words(r, s, start, we, 0.0f, false) > width - static_cast<f32>(indent) * sp)
          break;
        best = we;
      }
      hint_at[static_cast<usize>(hint_count)] = HintLine{start, best, static_cast<f32>(indent) * sp};
      ++hint_count;
      for (start = best; start < end && s[static_cast<usize>(start)] == ' ';)
        ++start;
    } while (start < end && hint_count < kHintLines);
    if (end >= len)
      break;
    i = end + 1;
  }
}

// --- the menu's layout ----------------------------------------------------------------------------------

int kind_of(const Grid& g, int row) noexcept { return g.rows[static_cast<usize>(row)].kind; }

f32 row_height_fp(const Grid& g, int row) noexcept {
  const int kind = kind_of(g, row);
  if (kind == kGap && row > 0 && kind_of(g, row - 1) == kTitle)
    return kTitleGapFp;
  return kRowFp[kind].height;
}

bool shows_controls(const Grid& g) noexcept {
  return std::ranges::any_of(std::span(g.rows).first(static_cast<usize>(g.n)),
                             [](const GRow& r) noexcept { return r.kind == kItem; });
}

f32 menu_height_fp(const Grid& g) noexcept {
  f32 h = 2.0f * kMenuPadFp;
  if (shows_controls(g))
    h += kRowFp[kGap].height + kGuideFp;
  for (int r = 0; r < g.n; ++r)
    h += row_height_fp(g, r);
  return h;
}

// the title rows: where the breadcrumb's path ends and the menu's own name starts
void find_crumbs(const Grid& g, MRow& r) noexcept {
  r.crumb_end = 0;
  r.last_title_row = -1;
  for (int row = 0; row < g.n && kind_of(g, row) == kTitle; ++row)
    r.last_title_row = row;
  if (r.last_title_row >= 0) {  // after the last " > " of the breadcrumb
    const auto& ch = g.rows[static_cast<usize>(r.last_title_row)].ch;
    for (int c = 1; c < kCols; ++c)
      if (ch[static_cast<usize>(c)] == '>' && ch[static_cast<usize>(c) - 1] == ' ')
        r.crumb_end = c + 1;
  }
}

void set_row(const Grid& g, MRow& r, int row) noexcept {
  r.g = &g.rows[static_cast<usize>(row)];
  r.align = &g.align[static_cast<usize>(row)];
  r.row = row;
  r.kind = kind_of(g, row);
  r.grid = r.g->grid;
  r.h = row_height_fp(g, row) * fp_px;
}

// the menu's value column (the switches right-aligned at it, after the longest label with a gap; 0 when
// there are none) and the right end of everything in it, from the grid's left edge. Every row is measured
// as the cursor's bold sets it, so the column and the menu's width stay put as it moves.
void menu_layout(const Grid& g, f32& value_right, f32& content) noexcept {
  const int force = style_force;
  style_force = kSelected;
  MRow r{};
  r.cols = g.cols;
  find_crumbs(g, r);
  f32 labels = 0.0f, values = 0.0f, ends = 0.0f, gap = 0.0f;
  for (int row = 0; row < g.n; ++row) {
    set_row(g, r, row);
    r.cols = g.cols;
    if (r.kind != kTitle && r.kind != kHeading && r.kind != kItem && r.kind != kLine)
      continue;
    if (!row_setup(r))
      continue;
    if (r.kind == kItem && r.switch_from < g.cols) {
      const int from = r.switch_from;
      r.cols = from;  // the label alone
      const f32 label = menu_cells(r, 0, false);
      r.cols = g.cols;
      f32 value = menu_cells(r, from, false) - col_x(r, from);
      if (r.g->widest[0]) {  // room for its widest value (a number's maximum, an option's longest)
        const FontFace face = face_at(r, from, kSelected);
        const f32 more = measure_text(std::string_view(r.g->widest.data()), face, r.em) -
                         measure_text(std::string_view(r.g->shown.data()), face, r.em);
        value += std::max(0.0f, more);
      }
      labels = std::max(labels, label);
      values = std::max(values, value);
      gap = static_cast<f32>(r.em) * 1.5f;
      continue;
    }
    const f32 end = menu_cells(r, 0, false) + (r.opens_at >= 0 ? static_cast<f32>(r.em) * 1.4f : 0.0f);
    ends = std::max(ends, end);
  }
  if (!g.inner_widest.empty()) {  // a list inside: as wide as its longest line, at its rows' indent
    const int text_h = static_cast<int>(kRowFp[kItem].text * fp_px + 0.5f);
    const i32 em = game_font_em_for_height(FontFace::Regular, text_h);
    const f32 end = static_cast<f32>(cell_x(kItemCol)) + static_cast<f32>(em) * kIndentEm * static_cast<f32>(g.inner_indent) +
                    measure_text(g.inner_widest, FontFace::Bold, em);
    ends = std::max(ends, end);
  }
  style_force = force;
  value_right = values > 0.0f ? labels + gap + values : 0.0f;
  content = std::max(value_right, ends);
}

// the controls at the menu's foot, from x: select, return and close as they're bound; drawn or only
// measured; returns where they end
f32 draw_controls(const Grid& g, MRow& r, f32 x, bool draw) noexcept {
  const int text_h = static_cast<int>(kRowFp[kHint].text * fp_px + 0.5f);
  r.kind = kHint;
  r.em = game_font_em_for_height(FontFace::Regular, text_h);
  const f32 cap = cap_height(FontFace::Regular, r.em);
  r.baseline = static_cast<i32>((r.h + cap) / 2.0f + 0.5f);
  static constexpr std::array<std::string_view, 3> kWhat = {"select", "return", "close"};
  const u32 dim = kStyleDefs[kDim].rgb, bright = kStyleDefs[kNormal].rgb;
  const f32 gap = static_cast<f32>(r.em) * 0.3f;
  f32 end = x;
  for (int i = 0; i < 3; ++i) {  // "what [button]", as the game's guide
    const std::string_view what = ui_tr(kWhat[i]);
    if (draw)
      draw_run(r, what.data(), static_cast<int>(what.size()), FontFace::Regular, x, dim);
    x += measure_text(what, FontFace::Regular, r.em) + gap;
    const u32 bind = g.binds[i];
    for (int b = 0, n = platform::bind_length(bind); b < n; ++b) {
      if (b) {
        x += gap;
        if (draw)
          draw_run(r, "+", 1, FontFace::Regular, x, dim);
        x += measure_text("+", FontFace::Regular, r.em) + gap;
      }
      const u32 glyph = button_index_to_glyph(platform::bind_button(bind, b));
      if (glyph) {
        x += button_glyph(r, glyph, x, draw, bright);
      } else {  // SL / SR: by name
        const std::string_view one = platform::button_name(platform::bind_button(bind, b));
        if (draw)
          draw_run(r, one.data(), static_cast<int>(one.size()), FontFace::Regular, x, bright);
        x += measure_text(one, FontFace::Regular, r.em);
      }
    }
    end = x;
    x += static_cast<f32>(r.em) * 1.3f;
  }
  return end;
}

// The menu's box (its grid with BOX_PAD round what's in it, its selection reaching kSelectOver past its
// last cell): its size, and its value column.
struct MenuSize {
  i32 w = 0, h = 0;
  f32 value_right = 0.0f;
};

MenuSize menu_size(const Grid& g) noexcept {
  MenuSize s{};
  f32 content = 0.0f;
  menu_layout(g, s.value_right, content);
  // as wide as what's in it and its controls; and at least 0.7 of gz's width, which holds its longest
  // hint in the rows the menu keeps for it (the game's type is narrower than gz's cells)
  f32 need = content;
  const f32 least = 0.7f * static_cast<f32>(g.cols - kItemCol) * kCellW * fp_px + static_cast<f32>(cell_x(kItemCol));
  need = std::max(least, need);
  if (shows_controls(g)) {
    MRow r{};
    r.h = kGuideFp * fp_px;
    const f32 controls = draw_controls(g, r, static_cast<f32>(cell_x(kItemCol)), false);
    need = std::max(controls, need);
  }
  s.w = static_cast<i32>(need + kCellW * fp_px + 0.999f);  // the grid's right margin after it
  const f32 el = kBoxPadX - kCellW, er = kSelectOver + kBoxPadX - kCellW;
  s.h = static_cast<i32>((menu_height_fp(g) + 2.0f * kMenuEdgeY) * fp_px + 0.999f);
  s.w += static_cast<i32>((el + er) * fp_px + 0.999f);
  return s;
}

// The game's ornament line, as its info boxes have under their title, from x0 to x1 with its line at y,
// h high: its picture's curl at each end facing out and its line stretched between.
bool ornament_line(f32 x0, f32 x1, f32 y, f32 h, GpuColor colour) noexcept {
  constexpr f32 kLineCap = 0.6f, kLineAt = 0.62f;
  const f32 cap = 240.0f * kLineCap * h / 43.0f, top = y - kLineAt * h;
  if (!game_pic_ready(GamePic::Line) || 2.0f * cap > x1 - x0)
    return false;
  const std::array<f32, 4> left = {0.0f, 0.0f, kLineCap, 1.0f}, line = {0.75f, 0.0f, 0.9f, 1.0f},
                           right = {kLineCap, 0.0f, 0.0f, 1.0f};
  push_game_pic(GamePic::Line, x0, top, cap, h, left, colour);
  push_game_pic(GamePic::Line, x0 + cap, top, x1 - x0 - 2.0f * cap, h, line, colour);
  push_game_pic(GamePic::Line, x1 - cap, top, cap, h, right, colour);
  return true;
}

// One of the game's pictures (tw x th texels) stretched down a w x h box with its ends kept (its first and
// last `cap` texels, scaled as its width is); tinted by `colour`, or with `map` its black and white mapped
// to map[0] and map[1] (at colour's alpha).
void picture_bar_down(GamePic pic, f32 tw, f32 th, f32 x, f32 y, f32 w, f32 h, f32 cap, GpuColor colour,
                      const GpuColor* map) noexcept {
  if (tw <= 0.0f || w <= 0.0f || h <= 0.0f)
    return;
  f32 end = cap * w / tw;  // an end on screen
  if (2.0f * end > h)
    end = h / 2.0f;
  const f32 c = cap / th;  // an end in the picture
  const std::array<f32, 4> at = {0.0f, end, h - end, h}, st = {0.0f, c, 1.0f - c, 1.0f};
  for (int k = 0; k < 3; ++k) {
    const std::array<f32, 4> crop = {0.0f, st[k], 1.0f, st[k + 1]};
    if (map)
      push_game_pic_mapped(pic, x, y + at[k], w, at[k + 1] - at[k], crop, map[0], map[1], colour.a);
    else
      push_game_pic(pic, x, y + at[k], w, at[k + 1] - at[k], crop, colour);
  }
}

bool scroll_bar_shown(const Grid& g) noexcept {
  return g.scroll_rows && game_pic_ready(GamePic::ScrollBase) && game_pic_ready(GamePic::ScrollBar);
}

// The game's scroll bar (ScrollBarBase_00, ScrollBar_00): the track a shade lighter than the box over the
// rows, its thumb for the `rows` of `items` shown from `top` in the menu's gold
void scroll_bar(f32 bx, f32 y, const f32* row_top, int row, int rows, int items, int top) noexcept {
  const f32 bw = kScrollW * fp_px;
  const f32 by = y + row_top[row], bh = row_top[row + rows] - row_top[row];
  picture_bar_down(GamePic::ScrollBase, 32.0f, 312.0f, bx, by, bw, bh, 26.0f, colour(kStyleDefs[kFaint].rgb, 0.7f),
                   nullptr);
  const f32 tw = bw * kThumbW, inset = (bw - tw) / 2.0f;  // the thumb runs inside the track
  const f32 run = bh - 2.0f * inset;
  const f32 share = items > rows ? static_cast<f32>(rows) / static_cast<f32>(items) : 1.0f;
  const f32 th = std::max(3.0f * tw, run * share);
  const int last = items - rows;
  const f32 ty = by + inset + (run - th) * (last > 0 ? static_cast<f32>(top) / static_cast<f32>(last) : 0.0f);
  static constexpr std::array<GpuColor, 2> kGold = {{{0.62f, 0.48f, 0.22f, 0.0f}, {1.0f, 0.93f, 0.70f, 1.0f}}};
  picture_bar_down(GamePic::ScrollBar, 22.0f, 136.0f, bx + inset, ty, tw, th, 12.0f, GpuColor{1.0f, 1.0f, 1.0f, gpu_fade},
                   kGold.data());
}

// the menu's rows in its grid's place (x, y, w, h), at alpha
void draw_list(const Grid& g, f32 x, f32 y, f32 w, f32 h, f32 value_right, f32 alpha) noexcept {
  const f32 cell = kCellW * fp_px;
  MRow r{};
  r.cols = g.cols;
  r.right = w - cell;  // what's in it ends there (menu_size)
  r.value_right = value_right;
  find_crumbs(g, r);
  int hint_line = -1;
  f32 top = kMenuPadFp * fp_px;
  int prev = kText;
  std::array<f32, kGridRows + 1> row_top{};
  for (int row = 0; row < g.n; ++row) {
    row_top[static_cast<usize>(row)] = top;
    row_top[static_cast<usize>(row) + 1] = top + row_height_fp(g, row) * fp_px;
    set_row(g, r, row);
    if (top + r.h > h)
      break;
    gpu_x = x;
    gpu_y = y + static_cast<f32>(static_cast<int>(top + 0.5f));
    gpu_fade = alpha;
    if (r.kind == kGap && prev == kTitle) {  // the game's ornament line under the title
      const f32 x0 = gpu_x + static_cast<f32>(cell_x(0)) - 6.0f * fp_px, x1 = gpu_x + r.right + (kSelectOver + 6.0f) * fp_px;
      if (!ornament_line(x0, x1, gpu_y + r.h * kLineInGap, 9.0f * fp_px, colour(kStyleDefs[kDim].rgb))) {
        const f32 line = fp_px * 0.5f < 1.0f ? 1.0f : static_cast<f32>(static_cast<int>(fp_px * 0.5f + 0.5f));
        push_rect(x0, gpu_y + r.h * kLineInGap - line / 2.0f, x1 - x0, line, colour(kStyleDefs[kDim].rgb, 0.6f));
      }
    } else if (r.kind == kHint && gpu_fade > 0.0f) {  // the hint, wrapped by its own type
      row_metrics(r);
      if (hint_line < 0) {
        wrap_hint(r, g.hint, r.right - static_cast<f32>(cell_x(kItemCol)));
        hint_line = 0;
      }
      if (hint_line < hint_count)
        hint_words(r, g.hint, hint_at[static_cast<usize>(hint_line)].from, hint_at[static_cast<usize>(hint_line)].to,
                   static_cast<f32>(cell_x(kItemCol)) + hint_at[static_cast<usize>(hint_line)].indent, true);
      ++hint_line;
    } else if (r.kind != kGap && r.kind != kSkip && gpu_fade > 0.0f) {
      menu_row(r);
    }
    prev = r.kind;
    top += r.h;
  }
  gpu_fade = alpha;
  if (!cursor_still)
    cursor_leaving();
  if (scroll_bar_shown(g) && g.scroll_row >= 0 && g.scroll_row + g.scroll_rows <= g.n)
    // the game's scroll bar left of the list (in gz's column of its ^ / v)
    scroll_bar(x + static_cast<f32>(cell_x(0)) + (kCellW - kScrollW) / 2.0f * fp_px, y, row_top.data(), g.scroll_row,
               g.scroll_rows, g.scroll_items, g.scroll_top);
  if (g.inner_rows && g.inner_row + g.inner_rows <= g.n && scroll_bar_shown(g)) {
    // a list inside it: its own bar in the room its rows are indented by, under the heading. On gz's grid
    // (the watches) that's half way to their cells; in the game's type a quarter em in from the heading
    f32 bar_mid = static_cast<f32>(cell_x(kItemCol) + cell_x(kItemIndentCol)) / 2.0f;
    if (!g.rows[static_cast<usize>(g.inner_row)].grid) {
      const int text_h = static_cast<int>(kRowFp[kind_of(g, g.inner_row)].text * fp_px + 0.5f);
      bar_mid = static_cast<f32>(cell_x(kItemCol)) +
                static_cast<f32>(game_font_em_for_height(FontFace::Regular, text_h)) * kIndentEm / 2.0f;
    }
    scroll_bar(x + bar_mid - kScrollW * fp_px / 2.0f, y, row_top.data(), g.inner_row, g.inner_rows, g.inner_items,
               g.inner_top);
  }
  top += kRowFp[kGap].height * fp_px;
  r.h = kGuideFp * fp_px;
  if (shows_controls(g) && top + r.h <= h) {
    gpu_x = x;
    gpu_y = y + static_cast<f32>(static_cast<int>(top + 0.5f));
    draw_controls(g, r, static_cast<f32>(cell_x(kItemCol)), true);
  }
  gpu_fade = 1.0f;
}

// --- the menu's motion ------------------------------------------------------------------------------
// Only what keeps the eye on its place moves: going into a menu or back out of one. The box grows or
// shrinks from its fixed top-left corner to the new menu's size, the old menu fades out quickly and the
// new one fades in with a small slide from where it came. All under 200 ms on a strong ease-out.
constexpr f32 kSizeMs = 180.0f;
constexpr f32 kInMs = 170.0f;
constexpr f32 kOutMs = 90.0f;
constexpr f32 kSlideFp = 8.0f;
constexpr f32 kGoneMs = 100.0f;  // not drawn this long: the menu was closed, and opens where it is

// the strong ease-out, cubic-bezier(0.23, 1, 0.32, 1), at t (0..1)
f32 ease_out(f32 t) noexcept {
  if (t <= 0.0f)
    return 0.0f;
  if (t >= 1.0f)
    return 1.0f;
  constexpr f32 x1 = 0.23f, y1 = 1.0f, x2 = 0.32f, y2 = 1.0f;
  f32 u = t;
  for (int i = 0; i < 6; ++i) {
    const f32 v = 1.0f - u;
    const f32 x = 3.0f * v * v * u * x1 + 3.0f * v * u * u * x2 + u * u * u - t;
    const f32 dx = 3.0f * v * v * x1 + 6.0f * v * u * (x2 - x1) + 3.0f * u * u * (1.0f - x2);
    if (dx > -1e-5f && dx < 1e-5f)
      break;
    u = std::clamp(u - x / dx, 0.0f, 1.0f);
  }
  const f32 v = 1.0f - u;
  return 3.0f * v * v * u * y1 + 3.0f * v * u * u * y2 + u * u * u;
}

struct Motion {
  u64 drawn = 0;  // when the menu was last drawn
  f32 w = 0.0f, h = 0.0f;
  f32 from_w = 0.0f, from_h = 0.0f, to_w = 0.0f, to_h = 0.0f;
  u64 size_start = 0;
  f32 last_w = 0.0f, last_h = 0.0f, last_value_right = 0.0f, old_w = 0.0f, old_h = 0.0f, old_value_right = 0.0f;
  int dir = 0;  // the change: 1 deeper, -1 back, 0 sideways
  u64 change_start = 0;
  bool changing = false;
};
constinit Motion g_motion{};
constinit TextPanel g_last_panel{};  // the menu as last drawn
constinit TextPanel g_old_panel{};   // the one fading out

// how deep the menu is: its breadcrumb's " >"
int depth_of(const TextPanel& panel) noexcept {
  const std::string_view crumb(panel.crumb.data());
  int n = 0;
  for (usize c = 1; c < crumb.size(); ++c)
    n += crumb[c] == '>' && crumb[c - 1] == ' ';
  return n;
}

bool same_menu(const TextPanel& a, const TextPanel& b) noexcept {
  return std::string_view(a.crumb.data()) == std::string_view(b.crumb.data());
}

void menu_box_size(const TextPanel& panel, f32 w, f32 h, u64 now, f32& bw, f32& bh) noexcept {
  const bool fresh = !g_motion.drawn || ticks_to_ms(now - g_motion.drawn) > kGoneMs;
  if (fresh) {
    g_motion.w = g_motion.from_w = g_motion.to_w = w;
    g_motion.h = g_motion.from_h = g_motion.to_h = h;
    g_motion.changing = false;
  } else {
    if (w != g_motion.to_w || h != g_motion.to_h) {  // a new size: from where the box is now
      g_motion.from_w = g_motion.w, g_motion.from_h = g_motion.h;
      g_motion.to_w = w, g_motion.to_h = h;
      g_motion.size_start = now;
    }
    const f32 e = ease_out(ticks_to_ms(now - g_motion.size_start) / kSizeMs);
    g_motion.w = g_motion.from_w + (g_motion.to_w - g_motion.from_w) * e;
    g_motion.h = g_motion.from_h + (g_motion.to_h - g_motion.from_h) * e;
    if (!same_menu(panel, g_last_panel)) {  // another menu: the last one fades out
      cursor_jump = true, cursor_was.on = false;
      const int a = depth_of(panel), b = depth_of(g_last_panel);
      g_motion.dir = a > b ? 1 : a < b ? -1 : 0;
      g_old_panel = g_last_panel;
      g_motion.old_w = g_motion.last_w, g_motion.old_h = g_motion.last_h;
      g_motion.old_value_right = g_motion.last_value_right;
      g_motion.change_start = now;
      g_motion.changing = true;
    }
  }
  bw = g_motion.w;
  bh = g_motion.h;
}

// the menu's content: the new one fading and sliding in, the old one fading out
void draw_menu_moving(const TextPanel& panel, f32 x, f32 y, f32 w, f32 h, f32 value_right) noexcept {
  const u64 now = platform::monotonic_ticks();
  f32 alpha = 1.0f, dx = 0.0f;
  if (g_motion.changing) {
    const f32 t = ticks_to_ms(now - g_motion.change_start);
    if (t < kOutMs) {  // the old menu, going
      build_grid(g_old_panel, g_old_grid);
      plan_numbers(g_old_grid);
      const f32 out = 1.0f - ease_out(t / kOutMs);
      cursor_still = true;
      draw_list(g_old_grid, x - static_cast<f32>(g_motion.dir) * kSlideFp * fp_px * (1.0f - out), y, g_motion.old_w,
                g_motion.old_h, g_motion.old_value_right, out);
      cursor_still = false;
    }
    const f32 in = ease_out(t / kInMs);
    alpha = in;
    dx = static_cast<f32>(g_motion.dir) * kSlideFp * fp_px * (1.0f - in);
    if (t >= kInMs)
      g_motion.changing = false;
  }
  draw_list(g_grid, x + dx, y, w, h, value_right, alpha);
  g_last_panel = panel;
  g_motion.last_w = w, g_motion.last_h = h, g_motion.last_value_right = value_right;
  g_motion.drawn = now ? now : 1;
}

}  // namespace

// The menu's rows (gz's grid: the title, a gap, items, a gap and the hint, each counted as the tallest
// row) that fit between its top and the margin at this scale.
i32 menu_rows_for(i32 area_h, f32 fp, MenuPosition position) noexcept {
  i32 x = 0, y = 0;
  get_menu_position(position, x, y);
  
  const i32 scale = static_cast<i32>(fp * static_cast<f32>(kScaleOne) + 0.5f);
  const i32 margin = 8 * scale / kScaleOne;
  const i32 menu_y = (position >= MenuPosition::NOT_CENTERED) ? (area_h * y / 1000) : (margin * 2);
  const i32 space = area_h - menu_y - margin;
  f32 f = static_cast<f32>(space) * kScaleOne / static_cast<f32>(scale) - 2.0f * kMenuPadFp - 2.0f * kMenuEdgeY -
          kRowFp[kGap].height - kGuideFp;
  f -= kTitleGapFp - kRowFp[kGap].height;
  f += 2.0f * (kRowUnitFp - kRowFp[kGap].height) - (kRowFp[kTitle].height - kRowUnitFp);
  const i32 fit = f > 0.0f ? static_cast<i32>(f / kRowUnitFp) : 0;
  return std::clamp(fit, 6, static_cast<i32>(kPanelRows));
}

// The control guide: its lines of hint words (button names as glyphs) on
// the band the watches sit on, fading out at both ends, centred across the picture's foot.
void emit_guide_band_gpu(std::string_view text, i32 tex_w, i32 tex_h, f32 fp, f32 alpha) noexcept {
  if (text.empty() || alpha <= 0.0f)
    return;
  constexpr f32 kGuideRowFp = 14.0f, kGuidePadEm = 0.9f, kGuideFadeEm = 2.5f, kGuideUpFp = 6.0f;
  constexpr int kGuideLines = 3;
  fp_px = fp;
  g_scale = static_cast<i32>(fp * static_cast<f32>(kScaleOne) + 0.5f);
  const i32 margin = 8 * g_scale / kScaleOne;
  static constinit GRow empty{};
  MRow r{};
  r.g = &empty;
  r.kind = kHint;
  r.cols = kCols;
  r.switch_from = r.indent_from = kCols;
  r.opens_at = -1;
  r.h = kGuideRowFp * fp_px;
  row_metrics(r);
  gpu_fade = alpha;  // the band and its words fade in and out together
  std::array<int, kGuideLines> from{}, to{};
  int lines = 0;
  std::array<f32, kGuideLines> line_w{};
  f32 text_w = 0.0f;
  const int len = static_cast<int>(text.size());
  for (int i = 0; i <= len && lines < kGuideLines;) {
    int e = i;
    while (e < len && text[static_cast<usize>(e)] != '\n')
      ++e;
    from[lines] = i, to[lines] = e;
    line_w[lines] = hint_words(r, text, i, e, 0.0f, false);
    text_w = std::max(text_w, line_w[lines]);
    ++lines;
    i = e + 1;
  }
  const f32 fade = static_cast<f32>(r.em) * kGuideFadeEm, pad = static_cast<f32>(r.em) * kGuidePadEm;
  const f32 bw = text_w + 2.0f * (fade + pad), bh = r.h * static_cast<f32>(lines) + pad;
  const f32 x = (static_cast<f32>(tex_w) - bw) / 2.0f;
  const f32 y = static_cast<f32>(tex_h) - static_cast<f32>(margin) - kGuideUpFp * fp_px - bh;
  draw_band(x, y, bw, bh, fade, fade, 0.0f, 0.0f, alpha);
  for (int l = 0; l < lines; ++l) {
    gpu_x = x + fade + pad + (text_w - line_w[l]) / 2.0f;
    gpu_y = y + pad / 2.0f + r.h * static_cast<f32>(l);
    hint_words(r, text, from[l], to[l], 0.0f, true);
  }
  gpu_fade = 1.0f;
}

// A row of button glyphs (0: a triangle, up when is_up), each followed by its text, as the game's
// own prompts: centred on cx with its middle at mid. measure_only: just the width.
struct HintPart {
  u32 glyph;
  bool is_up;
  std::string_view text;
};
f32 hint_row(std::span<const HintPart> parts, f32 cx, f32 mid, f32 text_h, bool measure_only) noexcept {
  constexpr f32 kTriW = 0.72f, kTriH = 0.6f, kSectionGap = 1.4f;  // in the text's height
  const i32 em = game_font_em_for_height(FontFace::Regular, static_cast<i32>(text_h + 0.5f));
  const i32 gem = glyph_em(em);
  const f32 space = static_cast<f32>(em) * 0.3f, gap = kSectionGap * text_h;
  const f32 tri_w = kTriW * text_h, tri_h = kTriH * text_h;
  auto mark_w = [&](const HintPart& p) noexcept {
    if (p.glyph == 0)
      return tri_w;
    const auto* g = game_font_glyph(FontFace::Glyphs, p.glyph, gem);
    return g ? static_cast<f32>(g->w) : 0.0f;
  };
  f32 content = 0.0f;
  bool first = true;
  for (const HintPart& p : parts) {
    if (p.text.empty())
      continue;
    content += (first ? 0.0f : gap) + mark_w(p) + space + measure_text(p.text, FontFace::Regular, em);
    first = false;
  }
  if (measure_only)
    return content;
  const f32 baseline = mid + cap_height(FontFace::Regular, em) / 2.0f;
  const GpuColor white = colour(0xFFFFFFu);
  f32 pen = cx - content / 2.0f;
  first = true;
  for (const HintPart& p : parts) {
    if (p.text.empty())
      continue;
    if (!first)
      pen += gap;
    first = false;
    if (p.glyph == 0) {
      const f32 t = p.is_up ? -1.0f : 1.0f;  // the tip's side
      push_tri_2d(pen, mid - t * tri_h / 2.0f, pen + tri_w, mid - t * tri_h / 2.0f, pen + tri_w / 2.0f,
                  mid + t * tri_h / 2.0f, white);
    } else if (const auto* g = game_font_glyph(FontFace::Glyphs, p.glyph, gem)) {
      const f32 base = mid - (static_cast<f32>(g->yoff) + static_cast<f32>(g->h) / 2.0f);
      push_glyph(FontFace::Glyphs, p.glyph, gem, pen - static_cast<f32>(g->xoff), base, white);
    }
    pen += mark_w(p) + space;
    push_run(pen, baseline, p.text, FontFace::Regular, em, white);
    pen += measure_text(p.text, FontFace::Regular, em);
  }
  return content;
}

// The gz picker (link > equips), drawn as the game's item wheel showing equipment: the kind's name on
// a band at the top with a dot per kind and the controls (as the game's prompts, d-pad up/down
// naming the next kinds), a row of boxes with the picked one at the centre of the
// screen in a white frame between chevrons, the one worn on gold, the picked one's name large under
// the row (and why it can't be picked). Over the game: the game isn't paused or blurred.
void emit_quick_pick_gpu(const QuickPickFrame& pick, i32 tex_w, i32 tex_h, f32 fp) noexcept {
  if (!pick.visible || pick.count == 0)
    return;
  // as the wheel, in the screen's height
  constexpr f32 kBandY = 0.214f, kBandTextH = 0.027f, kDotsY = 0.240f, kDotR = 0.0045f, kHintH = 0.022f;
  constexpr f32 kRowY = 0.47f, kBox = 0.137f, kStep = 0.212f, kFrame = 0.0045f, kPicked = 1.06f;
  constexpr f32 kNameY = 0.676f, kNameH = 0.05f, kNoteH = 0.024f, kFaintAlpha = 0.3f;
  constexpr u32 kBoxRgb = 0x2A2118u, kBoxEdgeRgb = 0x15100Bu, kBoxLineRgb = 0x4A3C2Au;
  constexpr u32 kGoldRgb = 0xB48C3Cu, kGoldEdgeRgb = 0xD2AE5Fu;
  fp_px = fp;
  g_scale = static_cast<i32>(fp * static_cast<f32>(kScaleOne) + 0.5f);
  const f32 w = static_cast<f32>(tex_w), h = static_cast<f32>(tex_h);
  const int n = std::min<int>(pick.count, static_cast<int>(kQuickPickMax));
  const int sel = std::min<int>(pick.selected, n - 1);
  gpu_fade = 1.0f;
  const GpuColor white = rgb_to_gpu(0xFFFFFFu, 1.0f);

  // the band at the top: the kind, a dot per kind (filled: this one), and the controls
  {
    const std::string_view title(pick.title.data());
    const i32 em = game_font_em_for_height(FontFace::Regular, static_cast<i32>(kBandTextH * h + 0.5f));
    const f32 tw = measure_text(title, FontFace::Regular, em);
    const f32 text_h = kBandTextH * h, hint_h = kHintH * h;
    const std::array<HintPart, 6> parts = {{{glyph::kDpadLeftRight, false, std::string_view(pick.hint_move.data())},
                                            {glyph::kBtnA, false, std::string_view(pick.hint_pick.data())},
                                            {glyph::kBtnB, false, std::string_view(pick.hint_leave.data())},
                                            {glyph::kMinus, false, std::string_view(pick.hint_options.data())},
                                            {glyph::kDpadUp, false, std::string_view(pick.hint_up.data())},
                                            {glyph::kDpadDown, false, std::string_view(pick.hint_down.data())}}};
    const f32 hint_w = hint_row(parts, 0.0f, 0.0f, hint_h, true);
    const f32 fade = 2.5f * text_h;
    const f32 hint_mid = kDotsY * h + 2.6f * hint_h;
    const f32 top = kBandY * h - text_h * 1.1f, bottom = hint_mid + hint_h * 1.1f;
    const f32 bw = std::max({tw, hint_w, 0.16f * h}) + 2.0f * fade;
    draw_band((w - bw) / 2.0f, top, bw, bottom - top, fade, fade, 0.0f, 0.0f, 0.7f);
    push_run((w - tw) / 2.0f, kBandY * h + cap_height(FontFace::Regular, em) / 2.0f, title, FontFace::Regular,
             em, white);
    if (pick.pages > 1) {
      const f32 r = kDotR * h, dstep = 4.0f * r;
      const f32 x0 = w / 2.0f - dstep * static_cast<f32>(pick.pages - 1) / 2.0f;
      for (int i = 0; i < pick.pages; ++i)
        draw_disc(x0 + dstep * static_cast<f32>(i), kDotsY * h, i == pick.page ? r : r * 0.7f,
                  rgb_to_gpu(i == pick.page ? 0xFFFFFFu : 0x9A968Eu, 1.0f));
    }
    (void)hint_row(parts, w / 2.0f, hint_mid, hint_h, false);
  }

  // the boxes, the picked one at the centre
  const f32 box = kBox * h, step = kStep * h, cy = kRowY * h, edge = std::max(1.0f, 0.12f * kFrame * h * 4.0f);
  auto outline = [](f32 x, f32 y, f32 bw, f32 bh, f32 t, GpuColor c) noexcept {
    push_rect(x, y, bw, t, c);
    push_rect(x, y + bh - t, bw, t, c);
    push_rect(x, y + t, t, bh - 2.0f * t, c);
    push_rect(x + bw - t, y + t, t, bh - 2.0f * t, c);
  };
  for (int i = 0; i < n; ++i) {
    const bool picked = i == sel;
    const f32 size = picked ? box * kPicked : box;
    const f32 cx = w / 2.0f + static_cast<f32>(i - sel) * step;
    if (cx + size / 2.0f < 0.0f || cx - size / 2.0f > w)
      continue;
    const f32 x = cx - size / 2.0f, y = cy - size / 2.0f;
    const bool worn = i + 1 == pick.worn_plus1;
    push_rect(x, y, size, size, rgb_to_gpu(worn ? kGoldRgb : kBoxRgb, worn ? 0.95f : 0.9f));
    outline(x, y, size, size, edge * 1.5f, rgb_to_gpu(worn ? kGoldEdgeRgb : kBoxEdgeRgb, 1.0f));
    const f32 inset = size * 0.06f;
    outline(x + inset, y + inset, size - 2.0f * inset, size - 2.0f * inset, edge * 0.6f,
            rgb_to_gpu(worn ? kGoldEdgeRgb : kBoxLineRgb, 0.8f));
    const GamePic pic = pick.pics[static_cast<usize>(i)];
    if (pic != GamePic::None) {  // nothing: an empty box, as the wheel's
      gpu_fade = ((pick.dim >> i) & 1u) ? kFaintAlpha : 1.0f;
      draw_picture(pic, cx, cy, size * 0.86f, size * 0.86f);
      gpu_fade = 1.0f;
    }
    if (picked) {
      const f32 t = kFrame * h;
      outline(x - t * 0.5f, y - t * 0.5f, size + t, size + t, t, white);
      const f32 ch = size * 0.24f;
      chevron(kLeft, ch, x - size * 0.2f, cy, white);
      chevron(kRight, ch, x + size * 1.2f, cy, white);
    }
  }

  // the picked one's name, large, with a shadow; then its note
  const std::string_view name(pick.names[static_cast<usize>(sel)].data());
  const i32 name_em = game_font_em_for_height(FontFace::Bold, static_cast<i32>(kNameH * h + 0.5f));
  const f32 nw = measure_text(name, FontFace::Bold, name_em), sh = std::max(1.0f, 0.003f * h);
  const f32 nb = kNameY * h + cap_height(FontFace::Bold, name_em) / 2.0f;
  push_run((w - nw) / 2.0f + sh, nb + sh, name, FontFace::Bold, name_em, rgb_to_gpu(0x000000u, 0.55f));
  push_run((w - nw) / 2.0f, nb, name, FontFace::Bold, name_em,
           rgb_to_gpu(((pick.dim >> sel) & 1u) ? kDimRgb : 0xFFF6E6u, 1.0f));
  if (pick.note[0] != '\0') {
    const std::string_view note(pick.note.data());
    const i32 note_em = game_font_em_for_height(FontFace::Regular, static_cast<i32>(kNoteH * h + 0.5f));
    const f32 tw = measure_text(note, FontFace::Regular, note_em);
    push_run((w - tw) / 2.0f, nb + 1.9f * kNoteH * h, note, FontFace::Regular, note_em, rgb_to_gpu(kDimRgb, 1.0f));
  }
}


void emit_menu_panel_gpu(const TextPanel& panel, i32 tex_w, i32 tex_h) noexcept {
  if (!panel.visible || panel.rows == 0)
    return;
  fp_px = compute_fp_px(panel.scale_units, tex_h);
  g_scale = static_cast<i32>(fp_px * static_cast<f32>(kScaleOne) + 0.5f);
  build_grid(panel, g_grid);
  plan_numbers(g_grid);
  const MenuSize size = menu_size(g_grid);

  // the box: at gz's place for the menu, kept inside the margin
  const i32 margin = 8 * g_scale / kScaleOne;
  i32 px = 0, py = 0;
  get_menu_position(panel.menu_position, px, py);
  i32 x = (tex_w * px / 1000);
  i32 y = (tex_h * py / 1000);
  
  
  // const i32 x = tex_w * kMenuXPermille / 1000, y = tex_h * kMenuYPermille / 1000;
  i32 w = size.w, h = size.h;
  w = std::min(w, tex_w - margin);
  h = std::min(h, tex_h - margin);
  if (w <= 0 || h <= 0)
    return;
  x -= w * px / 1000;
  if (panel.menu_position < MenuPosition::NOT_CENTERED) 
    y -= h * py / 1000;
    
  f32 bw = static_cast<f32>(w), bh = static_cast<f32>(h);
  const u64 now = platform::monotonic_ticks();
  menu_box_size(panel, bw, bh, now, bw, bh);
  // the box, as the game's info boxes: near black, with hard edges, at the backdrop opacity on a curve that
  // puts 60% at about the game's box's density (the default, 100%, is solid)
  const f32 op = std::clamp(static_cast<f32>(panel.menu_opacity) / 100.0f, 0.0f, 1.0f);
  const f32 clear = 1.0f - op;
  push_rect(static_cast<f32>(x), static_cast<f32>(y), bw, bh, rgb_to_gpu(kBandDarkRgb, 1.0f - clear * clear));
  // gz's grid of the menu sits inside it
  const f32 el = kBoxPadX - kCellW, er = kSelectOver + kBoxPadX - kCellW;
  const i32 gx = x + static_cast<i32>(el * fp_px + 0.5f), gy = y + static_cast<i32>(kMenuEdgeY * fp_px + 0.5f);
  const i32 gw = w - static_cast<i32>((el + er) * fp_px + 0.5f), gh = h - static_cast<i32>(2.0f * kMenuEdgeY * fp_px + 0.5f);
  if (gw <= 0 || gh <= 0)
    return;
  draw_menu_moving(panel, static_cast<f32>(gx), static_cast<f32>(gy), static_cast<f32>(gw), static_cast<f32>(gh),
                   size.value_right);
}

}  // namespace gz::render::gpu
