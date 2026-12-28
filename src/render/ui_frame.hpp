#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "core/triple_buffer.hpp"
#include "core/types.hpp"
#include "render/game_image.hpp"

namespace gz::render {

inline constexpr usize kPanelCols = 64;
inline constexpr usize kPanelRows = 28;
inline constexpr i32 kScaleOne = 16;  // 1.0x scale in 1/16th steps

// Inline menu/HUD icon codes.
namespace gfx_icon {
inline constexpr u8 kNone = 0;
inline constexpr u8 kRemove = 0x04;
inline constexpr u8 kFolder = 0x05;
inline constexpr u8 kWrench = 0x06;
inline constexpr u8 kUp = 0x07;
inline constexpr u8 kDown = 0x08;
inline constexpr u8 kAdd = 0x09;
inline constexpr u8 kRight = 0x0B;
inline constexpr u8 kLeft = 0x0C;
inline constexpr u8 kFolderAdd = 0x10;
inline constexpr u8 kFolderRemove = 0x11;
inline constexpr u8 kFolderUp = 0x12;
inline constexpr u8 kSave = 0x13;
inline constexpr u8 kSaveHere = 0x14;
inline constexpr u8 kSaveAdd = 0x15;
inline constexpr u8 kLock = 0x80;
inline constexpr u8 kUnlock = 0x81;
}  // namespace gfx_icon

enum class RowKind : u8 {
  Normal = 0,
  Title,
  Heading,
  Item,
  Submenu,
  ToggleOn,
  ToggleOff,
  Back,
  Hint,
  Gap,
  Line,
  Caption,
  Watch,
};

struct RowMeta {
  RowKind kind = RowKind::Normal;
  u8 indent = 0;
  bool selected = false;
  bool plain = false;       // For Line/Normal: normal white vs dim
  bool is_choice = false;   // Draws < value > chevrons around value
  bool grid = false;        // Monospace grid alignment (memory viewer, OSK, watches)
  bool shifted = false;     // a line under a heading, indented as the items under it are
  u8 squeeze_from = 0;      // Narrower columns from this col onward in grid mode
  i16 cursor_start = 0;     // Sub-range cursor start char (-1 = whole row; set in TextPanel::clear)
  i16 cursor_len = 0;       // Sub-range cursor length
  GamePic icon = GamePic::None;
  u8 gfx_icon = 0;
  std::array<char, 129> label{};  // gz's line: up to 128 characters
  std::array<char, 97> value{};   // a value: up to 96
  std::array<char, 24> widest{};  // the widest the value can be (a number's maximum, the longest choice)
};

enum class MenuPosition : u8 { 
  TopLeft, TopRight, BottomLeft, BottomRight, Centered, 
  UnderDPad, UnderItem, 
  COUNT, NOT_CENTERED = UnderDPad,
};

struct TextPanel {
  bool visible = false;
  bool is_menu = false;
  bool edit_alone = false;
  bool has_any_hint = false;
  u8 title_rows = 0;  // the breadcrumb's lines (crumb: one a '\n')
  u8 hint_rows = 0;   // the rows kept for the hint: the most any item of the menu takes
  i32 x = 0;
  i32 y = 0;
  i32 scale_units = 0;       // kScaleOne (16) units: 0=auto, 32=2x, 40=2.5x, 48=3x
  i32 menu_opacity = 0;      // 0..100 (default 60 set in clear())
  MenuPosition menu_position = MenuPosition::TopLeft;
  usize cols = 0;
  usize rows = 0;
  i32 scroll_first = 0;
  i32 scroll_visible = 0;
  i32 scroll_total = 0;
  i32 scroll_top = 0;
  i32 inner_first = 0;
  i32 inner_visible = 0;
  i32 inner_total = 0;
  i32 inner_top = 0;
  u32 bind_select = 0;
  u32 bind_return = 0;
  u32 bind_menu = 0;
  std::array<char, 192> crumb{};
  std::array<char, 256> hint{};
  std::array<char, 64> inner_widest{};  // a list inside: its longest line (on screen or not) ...
  u8 inner_indent = 0;                  // ... at this indent
  // The menu panel: the GPU UI's own words (render/gpu/ui_text.hpp kUiWords) in the menu's language.
  std::array<std::array<char, 48>, 5> ui_words{};
  bool translated = false;  // a language other than English is in use
  std::array<RowMeta, kPanelRows> row_meta{};

  void clear() noexcept;
  void set_row_meta(usize row, RowKind kind, u8 indent, bool selected, std::string_view label,
                    std::string_view value = {}) noexcept;
  void set_crumb(std::string_view text) noexcept;
  void set_hint(std::string_view text) noexcept;
};

enum class PanelCorner : u8 {
  TopLeft = 0,
  TopRight = 1,
  BottomLeft = 2,
  BottomRight = 3,
  TopCentre = 4,
  BottomCentre = 5,
  Custom = 6,
};

enum class InputDisplayStyle : u8 {
  Row = 0,
  Pro = 1,
  Minimal = 2,
};

enum class InputDisplaySize : u8 {
  Small = 0,
  Medium = 1,
  Large = 2,
};

enum class InputDisplayAttach : u8 {
  AboveWatches = 0,
  BelowWatches = 1,
  Free = 2,
};

struct WatchRow {
  std::array<char, 16> label{};
  std::array<char, 41> value{};  // up to 40 characters
  u32 rgb = 0;
  bool locked = false;
};

struct WatchFrame {
  bool visible = false;
  bool show_header = false;
  PanelCorner corner = PanelCorner::TopLeft;
  i32 x = 0;
  i32 y = 0;
  usize count = 0;
  std::array<WatchRow, 26> rows{};  // gz's 26 rows, the header taking the first
};

struct LogNoticeEntry {
  std::array<char, 96> text{};
  u32 rgb = 0;
  u16 age_frames = 0;
  u16 max_frames = 0;
};

struct LogFrame {
  usize count = 0;
  std::array<LogNoticeEntry, 8> entries{};
};

struct InputDisplayFrame {
  bool visible = false;
  bool show_background = false;
  bool show_lstick = false;
  bool show_rstick = false;
  bool show_buttons = false;
  InputDisplayStyle style = InputDisplayStyle::Row;
  InputDisplaySize size = InputDisplaySize::Small;
  InputDisplayAttach attach = InputDisplayAttach::AboveWatches;
  PanelCorner corner = PanelCorner::TopLeft;
  i32 x = 0;
  i32 y = 0;
  u32 buttons = 0;
  i32 lx = 0;
  i32 ly = 0;
  i32 rx = 0;
  i32 ry = 0;
  u8 controller = 0;  // 0=Pro, 1=Grip, 2=Console
};

struct GuideFrame {
  bool visible = false;
  f32 alpha = 0.0f;
  std::array<char, 192> text{};
};

struct HssFrame {
  bool visible = false;
  bool stored = false;
  bool uncertain = false;
  bool carried = false; // previously confirmed, not presently verifiable
  bool contact_pending = false;
  std::optional<bool> contact{};
  std::optional<bool> hookable{};
  std::array<char, 56> coords{};
  std::string_view aim{};  // optional independent diagnostic line; static label
  std::array<char, 64> aim_coords{}; // owned by published UiFrame, never a borrowed buffer
  std::string_view aim_confidence{}; // optional static diagnostic label
  // confidence must refer to an immutable label, as aim itself does.
  void set_aim_details(bool show_coords,f32 x,f32 y,f32 z,std::string_view confidence) noexcept;
  // Additional lines require an active aim label. Keep layout and
  // measurement in sync, including the case where stored HUD is off.
  u8 aim_extra_lines() const noexcept {
    return aim.empty()?0:u8((aim_coords[0]!=0)+!aim_confidence.empty());
  }
  u32 aim_rgb = 0;  // Zero sentinel keeps the large UiFrame buffer in .bss.

  static constexpr u32 kGreen = 0x64F591u;
  static constexpr u32 kAmber = 0xFFD06Bu;
  std::string_view label() const noexcept {
    if (carried)
      return "Have HSS: carried";
    if (uncertain)
      return "Have HSS: ?";
    return stored ? "Have HSS: yes" : "Have HSS: no";
  }
  u32 rgb() const noexcept { return (carried || uncertain) ? kAmber : (stored ? kGreen : 0xFF5959u); }
  std::string_view contact_label() const noexcept {
    if (!stored)
      return {};
    if (contact_pending)
      return "Contact: pending";
    if (!contact)
      return "Contact: ?";
    if (*contact && hookable)
      return *hookable ? "Contact: hookable" : "Contact: clank";
    return *contact ? "Contact: unknown" : "Contact: no";
  }
  u32 contact_rgb() const noexcept {
    if (!contact.value_or(false))
      return kAmber;
    if (!hookable) return kAmber;
    return *hookable ? kGreen : 0xFF5959u;
  }
};

struct PauseIconState {
  bool visible = false;
  bool stepping = false;
};

struct SplashState {
  bool visible = false;
  f32 alpha = 0.0f;
  std::array<char, 64> title{};
  std::array<char, 64> date{};
  std::array<char, 64> url{};
  std::array<char, 96> prompt{};
};

// A row of the game's pictures to pick one from, as the game's L/R quick menus show the items
// (link > equips with the gz picker), drawn as the game's wheel over the running game.
inline constexpr usize kQuickPickMax = 16;
struct QuickPickFrame {
  bool visible = false;
  u8 count = 0;
  u8 selected = 0;
  u8 worn_plus1 = 0;  // the choice worn now plus one, 0: none of them (zero: UiFrame stays in .bss)
  u16 dim = 0;     // bit i: choice i can't be picked (drawn faint)
  std::array<GamePic, kQuickPickMax> pics{};  // GamePic::None: a cross (nothing)
  std::array<std::array<char, 32>, kQuickPickMax> names{};
  std::array<char, 48> note{};  // under the name (why it can't be picked), or empty
  std::array<char, 32> title{};  // above the row: the kind of gear
  u8 page = 0;   // the kind's dot of `pages` under the title
  u8 pages = 0;
  // the controls, under the dots: d-left/right, A, B, minus, d-up and d-down's texts
  std::array<char, 32> hint_move{};  // d-left/right
  std::array<char, 32> hint_pick{};
  std::array<char, 32> hint_leave{};
  std::array<char, 32> hint_options{};  // minus
  std::array<char, 32> hint_up{};
  std::array<char, 32> hint_down{};
};

struct UiFrame {
  f32 opacity = 0.0f;
  i32 scale_units = 0;
  TextPanel menu{};
  QuickPickFrame quick_pick{};
  WatchFrame watches{};
  LogFrame log_notices{};
  InputDisplayFrame input_display{};
  HssFrame hss{};
  GuideFrame guide{};
  PauseIconState pause_icon{};
  SplashState splash{};

  bool has_panels() const noexcept {
    return menu.visible || watches.visible || input_display.visible || hss.visible || !hss.aim.empty() ||
           guide.visible || log_notices.count > 0 || splash.visible;
  }
};

// Publishes text panels from the game thread to the NVN render thread without locks.
TripleBuffer<UiFrame>& ui_frame_channel() noexcept;

// Bottom-right on-screen status notices.
//
// With a translator set, post_notice shows `text(msg)` and post_noticef formats with `fmt(fmt)`,
// which must return a NUL-terminated string with the same conversions as its argument.
struct NoticeTranslator {
  std::string_view (*text)(std::string_view en) noexcept = nullptr;
  std::string_view (*fmt)(std::string_view en) noexcept = nullptr;
};
void set_notice_translator(NoticeTranslator t) noexcept;
void post_notice(std::string_view msg, u32 rgb = 0xCDC8BEu) noexcept;
void post_noticef(const char* fmt, ...) noexcept;
void tick_notices(LogFrame& out) noexcept;
// Notices posted so far (the menu's own notice for a change is left out when the change posted
// one).
u32 notice_count() noexcept;

// The menu panel's rows (gz's grid) that fit under the HUD's D-pad at the menu's scale, found by
// the render thread; 0 until it has drawn.
i32 menu_rows_fit() noexcept;
// Something has been drawn on screen (until then the menu goes to the log as text).
bool drawn_on_screen() noexcept;
void set_drawn_on_screen() noexcept;
void set_menu_rows_fit(i32 rows) noexcept;

// Where the renderer really drew a panel placed by hand (PanelCorner::Custom), in thousandths of
// the visible area, after keeping it whole on screen; -1 until it has drawn it there since the
// reset. The renderer sets it, moving the panel in the menu follows it.
enum class MovedPanel : u8 { Watches, InputDisplay };
struct PanelPlace {
  i32 x = -1;
  i32 y = -1;
};
PanelPlace panel_drawn_at(MovedPanel panel) noexcept;
void set_panel_drawn_at(MovedPanel panel, i32 x, i32 y) noexcept;
void reset_panel_drawn_at(MovedPanel panel) noexcept;

}  // namespace gz::render
