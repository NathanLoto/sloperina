#include "render/ui_frame.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>

#include "core/string.hpp"
#include "platform/log.hpp"

namespace gz::render {

namespace {

constinit TripleBuffer<UiFrame> g_ui_frame{};

}  // namespace

TripleBuffer<UiFrame>& ui_frame_channel() noexcept { return g_ui_frame; }

void HssFrame::set_aim_details(bool show_coords,f32 x,f32 y,f32 z,std::string_view confidence) noexcept {
  aim_coords={};
  aim_confidence={};
  if (aim.empty()) return;
  if (show_coords)
    std::snprintf(aim_coords.data(),aim_coords.size(),"Aim X: %.2f   Y: %.2f   Z: %.2f",
                  double(x),double(y),double(z));
  aim_confidence=confidence;
}

void TextPanel::clear() noexcept {
  visible = is_menu = edit_alone = has_any_hint = false;
  title_rows = hint_rows = 0;
  x = y = 24;
  menu_position = MenuPosition::TopLeft;
  menu_opacity = 60;
  bind_select = bind_return = bind_menu = 0xFFFFFFFFu;
  cols = rows = 0;
  scroll_first = scroll_visible = scroll_total = scroll_top = 0;
  inner_first = inner_visible = inner_total = inner_top = 0;
  crumb[0] = hint[0] = inner_widest[0] = '\0';
  inner_indent = 0;
  for (auto& rm : row_meta) {
    rm = RowMeta{};
    rm.cursor_start = -1;
  }
}

void TextPanel::set_row_meta(usize row, RowKind kind, u8 indent, bool selected,
                             std::string_view label, std::string_view value) noexcept {
  if (row >= kPanelRows)
    return;
  auto& rm = row_meta[row];
  rm.kind = kind;
  rm.indent = indent;
  rm.selected = selected;
  copy_to_array(rm.label, label);
  copy_to_array(rm.value, value);
}

void TextPanel::set_crumb(std::string_view text) noexcept { copy_to_array(crumb, text); }

void TextPanel::set_hint(std::string_view text) noexcept { copy_to_array(hint, text); }

namespace {

constexpr usize kMaxLogNotices = 4;
constexpr u16 kNoticeTotalFrames = 120;  // 60 solid + 60 fade
constexpr usize kNoticeCols = 48;        // gz's log line

constinit std::array<LogNoticeEntry, kMaxLogNotices> g_notices{};
constinit NoticeTranslator g_notice_tr{};
constinit u32 g_notice_count = 0;
constinit std::atomic<i32> g_menu_rows_fit{0};
// panel_drawn_at's x and y, each plus one (0: not drawn there).
constinit std::array<std::atomic<i32>, 4> g_panel_drawn_at{};
constinit std::atomic<bool> g_drawn_on_screen{false};

}  // namespace

void set_notice_translator(NoticeTranslator t) noexcept { g_notice_tr = t; }

void post_notice(std::string_view msg, u32 rgb) noexcept {
  if (msg.empty())
    return;
  const std::string_view english = msg;
  if (g_notice_tr.text)
    msg = g_notice_tr.text(msg);
  for (usize i = kMaxLogNotices - 1; i > 0; --i)
    g_notices[i] = g_notices[i - 1];
  g_notices[0] = LogNoticeEntry{.rgb = rgb, .max_frames = kNoticeTotalFrames};
  copy_to_array(g_notices[0].text, sv_slice(msg, 0, kNoticeCols));
  ++g_notice_count;
  platform::log_printf("notice: %.*s", static_cast<int>(english.size()), english.data());
}

void post_noticef(const char* fmt, ...) noexcept {
  if (!fmt)
    return;
  const char* shown = g_notice_tr.fmt ? g_notice_tr.fmt(fmt).data() : fmt;
  std::array<char, 96> buf{};
  va_list va;
  va_start(va, fmt);
  const int n = std::vsnprintf(buf.data(), buf.size(), shown, va);
  va_end(va);
  if (n > 0)
    post_notice({buf.data(), std::min(static_cast<usize>(n), buf.size() - 1)});
}

void tick_notices(LogFrame& out) noexcept {
  out.count = 0;
  for (auto& e : g_notices) {
    if (e.text[0] == '\0')
      continue;
    if (++e.age_frames > e.max_frames) {
      e.text[0] = '\0';
      continue;
    }
    if (out.count < out.entries.size())
      out.entries[out.count++] = e;
  }
}

u32 notice_count() noexcept { return g_notice_count; }

i32 menu_rows_fit() noexcept { return g_menu_rows_fit.load(std::memory_order_relaxed); }

bool drawn_on_screen() noexcept { return g_drawn_on_screen.load(std::memory_order_relaxed); }

void set_drawn_on_screen() noexcept { g_drawn_on_screen.store(true, std::memory_order_relaxed); }

void set_menu_rows_fit(i32 rows) noexcept { g_menu_rows_fit.store(rows, std::memory_order_relaxed); }

PanelPlace panel_drawn_at(MovedPanel panel) noexcept {
  const usize i = static_cast<usize>(panel) * 2;
  return {g_panel_drawn_at[i].load(std::memory_order_relaxed) - 1,
          g_panel_drawn_at[i + 1].load(std::memory_order_relaxed) - 1};
}

void set_panel_drawn_at(MovedPanel panel, i32 x, i32 y) noexcept {
  const usize i = static_cast<usize>(panel) * 2;
  g_panel_drawn_at[i].store(x + 1, std::memory_order_relaxed);
  g_panel_drawn_at[i + 1].store(y + 1, std::memory_order_relaxed);
}

void reset_panel_drawn_at(MovedPanel panel) noexcept { set_panel_drawn_at(panel, -1, -1); }

}  // namespace gz::render
