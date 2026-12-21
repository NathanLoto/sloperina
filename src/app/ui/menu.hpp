#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

#include "app/binds.hpp"
#include "core/containers.hpp"
#include "core/string.hpp"
#include "core/types.hpp"
#include "render/ui_frame.hpp"
#include "render/game_image.hpp"

namespace gz::app {

inline constexpr usize kMaxMenuPages = 256;
inline constexpr usize kMaxItemsPerPage = 512;
// Page items come in chunks of kMenuChunkItems from one pool of kMenuChunks shared by every page.
inline constexpr usize kMenuChunkItems = 8;
inline constexpr usize kMenuChunks = 384;
inline constexpr usize kMaxMenuDepth = 16;
inline constexpr u16 kNoMenuPage = 0xFFFFu;
// A number whose value isn't known: shown "-", left/right do nothing.
inline constexpr i32 kNumUnknown = INT32_MIN;

// Zero-heap, trivially-copyable small-buffer callable for MenuBuilder actions & callbacks.
//
// The callable is placement-new'd into `storage_` (beginning its lifetime) and reached through
// std::launder. Copying a SmallFn copies the byte array, which implicitly creates the (trivially
// copyable, implicit-lifetime) callable in the copy, so SmallFn itself stays trivially copyable and
// can sit inside the MenuItemPayload variant.
template <typename Sig, usize MaxSize = 24>
class SmallFn;

template <typename R, typename... Args, usize MaxSize>
class SmallFn<R(Args...), MaxSize> {
  static constexpr usize kAlign = 8;

 public:
  constexpr SmallFn() noexcept = default;
  constexpr SmallFn(std::nullptr_t) noexcept {}

  template <typename F>
    requires(!std::same_as<std::decay_t<F>, SmallFn> &&
             !std::same_as<std::decay_t<F>, std::nullptr_t> &&
             std::is_trivially_copyable_v<std::decay_t<F>> &&
             std::is_trivially_destructible_v<std::decay_t<F>> &&
             sizeof(std::decay_t<F>) <= MaxSize && alignof(std::decay_t<F>) <= kAlign &&
             std::is_invocable_r_v<R, const std::decay_t<F>&, Args...>)
  SmallFn(F fn) noexcept {
    using Fn = std::decay_t<F>;
    ::new (static_cast<void*>(storage_)) Fn(fn);
    invoke_ = [](const std::byte* buf, Args... args) noexcept -> R {
      const Fn& f = *std::launder(reinterpret_cast<const Fn*>(buf));
      return static_cast<R>(f(static_cast<Args&&>(args)...));
    };
  }

  constexpr explicit operator bool() const noexcept { return invoke_ != nullptr; }
  R operator()(Args... args) const noexcept {
    if (invoke_)
      return invoke_(storage_, static_cast<Args&&>(args)...);
    if constexpr (!std::is_void_v<R>)
      return R{};
  }

 private:
  alignas(kAlign) std::byte storage_[MaxSize]{};
  R (*invoke_)(const std::byte*, Args...) noexcept = nullptr;
};

template <usize MaxSize = 24>
using SmallAction = SmallFn<void(), MaxSize>;

static_assert(std::is_trivially_copyable_v<SmallAction<>>);

struct LabelData {
  bool plain = false;  // true = normal white, false = dim
};
struct HeadingData {};
struct SubmenuData {
  u16 target_page = 0;
};
struct ToggleData {
  bool* ptr = nullptr;
  SmallAction<> on_change{};
  SmallFn<bool(), 16> get{};
  SmallFn<void(bool), 16> set{};
  // A value shown after the label, or none.
  SmallFn<void(StringSink&), 16> text{};

  bool has_binding() const noexcept { return ptr != nullptr || (bool(get) && bool(set)); }
  bool read() const noexcept { return ptr ? *ptr : get(); }
  void write(bool on) const noexcept {
    if (ptr)
      *ptr = on;
    else
      set(on);
  }
};
struct IntRangeData {
  i32* ptr = nullptr;
  i32 min_val = 0;
  i32 max_val = 0;
  i32 step = 1;
  bool wrap = true;
  i32 big_step = 10;
  SmallAction<> on_change{};
  SmallAction<> on_fill{};
  void (*format)(i32 val, StringSink& out) noexcept = nullptr;
};
struct ActionData {
  SmallAction<> fn{};
  // A value shown after the label ("label  value"), or none.
  SmallFn<void(StringSink&), 16> text{};
};
// A number read and written through the game: unknown (kNumUnknown) shows "-" and doesn't move;
// with a maximum, single steps wrap round and it's shown "< v > / max"; L runs `fill` if there is
// one.
struct NumberData {
  SmallFn<i32(), 16> get{};
  SmallFn<void(i32), 16> set{};
  SmallFn<i32(), 16> max{};  // none: no maximum (kNumUnknown: not known now)
  i32 min_val = 0;
  SmallAction<16> fill{};
  void (*format)(i32 val, StringSink& out) noexcept = nullptr;  // the value shown, if not a number
};
// Buttons in a row: d-left/right picks `part`, L presses it (held: again and again with
// press_repeat), each part with its own hint. `text` is the row's whole line.
struct ButtonsData {
  SmallFn<void(int), 16> press{};
  SmallFn<void(StringSink&), 16> text{};
  std::span<const std::string_view> part_hints{};
  u8 n_parts = 0;
  u8 part = 0;
  bool first_part = false;  // moved onto: its first part (no column carried over)
  bool press_repeat = false;
};
struct BackData {};
struct BindData {
  Command cmd = Command::Count;
};
struct ChoiceData {
  i32* ptr = nullptr;
  std::span<const std::string_view> options{};
  std::span<const render::GamePic> choice_icons{};
  SmallAction<> on_change{};
  SmallFn<i32(), 8> get{};
  SmallFn<void(i32), 8> set{};

  bool has_binding() const noexcept { return ptr != nullptr || (bool(get) && bool(set)); }
  i32 read_index() const noexcept { return ptr ? *ptr : (get ? get() : 0); }
  void write_index(i32 v) const noexcept {
    if (ptr)
      *ptr = v;
    else if (set)
      set(v);
  }
};
struct DynamicValueData {
  SmallFn<void(StringSink&)> format{};
  bool selectable = false;
  bool plain = false;
  // L activates the row when pressed, even with on_change set.
  bool activate_on_press = false;
  // While selected on a grid row: sets the cursor to `len` characters from `start` of the row's
  // text and returns true, or returns false for the usual cursor.
  bool (*cursor)(i16& start, i16& len) noexcept = nullptr;
  SmallAction<> on_activate{};
  SmallFn<void(int)> on_change{};
};

using MenuItemPayload = std::variant<LabelData, HeadingData, SubmenuData, ToggleData, IntRangeData,
                                     ActionData, BackData, BindData, ChoiceData, DynamicValueData,
                                     NumberData, ButtonsData>;

// Under -fno-exceptions a non-trivial alternative makes std::visit emit the
// valueless_by_exception -> abort() path (rejected by the lib/imports.txt link check).
static_assert(std::is_trivially_copyable_v<MenuItemPayload> &&
              std::is_trivially_destructible_v<MenuItemPayload>);

struct MenuItem;
// The part of a selected row's line that shows the cursor: true with its start and length.
using MenuCursorFn = bool (*)(const MenuItem& it, i16& start, i16& len) noexcept;

struct MenuItem {
  std::string_view label{};
  std::string_view hint{};  // none set: the kind's default; "": no hint
  // The name in the notice when it changes (none set: the label; "": no notice).
  std::string_view log_label{};
  // The hint while the row is edited (start_edit without a hint), and whether the menu then shows
  // only that hint.
  std::string_view edit_hint{};
  bool edit_alone = false;
  u8 indent = 0;
  u8 gfx_icon = 0;
  bool grid = false;
  u8 squeeze_from = 0;
  render::GamePic icon = render::GamePic::None;
  MenuCursorFn cursor = nullptr;
  // d-up/down on the row: true if it used them (a list inside the row scrolled).
  SmallFn<bool(int), 16> on_move{};
  MenuItemPayload data = LabelData{};
};

// A page's items, held in chunks of the shared item pool.
class MenuItems {
 public:
  template <typename Item>
  class Iter {
   public:
    Item& operator*() const noexcept { return (*items_)[i_]; }
    Iter& operator++() noexcept {
      ++i_;
      return *this;
    }
    bool operator==(const Iter& o) const noexcept { return i_ == o.i_; }

   private:
    friend class MenuItems;
    using Owner = std::conditional_t<std::is_const_v<Item>, const MenuItems, MenuItems>;
    Iter(Owner* items, usize i) noexcept : items_(items), i_(i) {}
    Owner* items_;
    usize i_;
  };

  usize size() const noexcept { return count_; }
  bool empty() const noexcept { return count_ == 0; }
  // At kMaxItemsPerPage, or the next item needs a chunk and the pool has none left.
  bool full() const noexcept;
  MenuItem& operator[](usize i) noexcept;
  const MenuItem& operator[](usize i) const noexcept;
  MenuItem& back() noexcept { return (*this)[count_ - 1]; }
  bool push_back(const MenuItem& it) noexcept;
  // Empties the page, giving its chunks back to the pool.
  void clear() noexcept;
  // Empties the pool, for when every page is dropped.
  static void reset_pool() noexcept;

  Iter<MenuItem> begin() noexcept { return {this, 0}; }
  Iter<MenuItem> end() noexcept { return {this, count_}; }
  Iter<const MenuItem> begin() const noexcept { return {this, 0}; }
  Iter<const MenuItem> end() const noexcept { return {this, count_}; }

 private:
  std::array<u16, kMaxItemsPerPage / kMenuChunkItems> chunks_{};  // pool chunk + 1, 0 for none
  u16 count_ = 0;
};

struct MenuPage {
  std::string_view title{};
  // The page return goes to, plus one (0: none, return closes the menu): the last page that added a
  // row opening it (`linked`), else the page it was last opened from.
  u16 parent_plus1 = 0;
  bool linked = false;
  u16 parent() const noexcept { return parent_plus1 ? static_cast<u16>(parent_plus1 - 1u) : kNoMenuPage; }
  void set_parent(u16 id) noexcept { parent_plus1 = id == kNoMenuPage ? u16{0} : static_cast<u16>(id + 1u); }
  MenuItems items{};
  SmallAction<> on_enter{};
  usize cursor = 0;
  usize scroll = 0;
  usize pinned = 0;
  usize pinned_end = 0;
  usize footer = 0;
  // A page of text: d-up/down scroll it, L presses the selected row (its return).
  bool scroll_text = false;
  // A list inside this page (the watches): rows [inner_first, + inner_rows) show inner_items
  // things from inner_top on, with a scroll bar of their own beside them; the panel is kept as
  // wide as inner_widest (at inner_indent) as it scrolls.
  i32 inner_first = 0;
  i32 inner_rows = 0;
  i32 inner_items = 0;
  i32 inner_top = 0;
  std::string_view inner_widest{};
  u8 inner_indent = 0;
};

// Modal per-frame input handler for a row being edited in place; returns false to stop editing.
using MenuEditFn = SmallFn<bool(u32 held, u32 pressed, u32 fired), 24>;

class MenuBuilder;

class MenuSystem {
 public:
  constexpr MenuSystem() noexcept = default;

  void reset() noexcept;
  // nullopt once all kMaxMenuPages are in use.
  std::optional<u16> create_page(std::string_view title) noexcept;
  MenuPage* page(u16 id) noexcept;
  // Clears `page_id`'s items and repopulates them through `build`, keeping the cursor in range
  // (for dynamic pages such as SD browsers that are rebuilt on entry).
  void rebuild_page(u16 page_id, SmallFn<void(MenuBuilder&)> build) noexcept;
  void finalize_pages() noexcept;

  bool is_open() const noexcept { return open_; }
  void set_open(bool o) noexcept;
  void toggle_open() noexcept { set_open(!open_); }

  // Goes to `page_id`, wherever it is: an edit ends; return goes to its parent.
  void goto_page(u16 page_id) noexcept;
  // `parent` adds a row that opens `page_id`: return from it goes there.
  void link_page(u16 page_id, u16 parent) noexcept;
  // Puts the cursor of the page on screen on `index`, as it is (a line of text too).
  void show_item(usize index) noexcept;
  // Opens the menu on `page_id` alone: return or B closes the menu.
  void open_alone(u16 page_id) noexcept;
  void refresh_page(u16 page_id) noexcept;

  void start_edit(MenuEditFn fn, std::string_view hint, bool alone = false) noexcept;
  // Edits the selected row with its own edit hint and edit_alone.
  void start_edit(MenuEditFn fn) noexcept;
  void stop_edit() noexcept;

  // An item's line on the menu's grid (the log's copy of the menu, the widths).
  static void item_line(const MenuItem& it, StringSink& out) noexcept;
  // The layout of a menu shown over the pages (the keyboard): its lines' widest (from column 0) and its
  // hints give its hint rows, its width in cells and its breadcrumb (the pages on screen, then `title`),
  // as a page's are set when it is drawn; the crumb's lines '\n' apart.
  struct OverLayout {
    usize hint_rows = 1;
    usize cols = 0;
    usize title_rows = 1;
    FixedString<192> crumb;
  };
  OverLayout over_layout(std::string_view title, usize items_w, std::span<const std::string_view> hints) const noexcept;

  // Leaves the page on screen for the one under it (closes the menu at the top).
  void go_back() noexcept;
  void handle_binds(BindManager& bm, u32 held, u32 pressed) noexcept;
  void render(render::TextPanel& out, i32 scale) noexcept;

  u16 root_page() const noexcept { return 0; }
  u16 current_page() const noexcept { return current_; }
  // The pages from the topmost (the root, or a page with no parent) to the one on screen, by
  // their parents.
  std::span<const u16> page_stack() const noexcept { return stack_.span(); }
  bool editing() const noexcept { return bool(edit_fn_); }
  // Opens the menu (where it was) and goes to the last page of `chain` (root first), as a remote
  // "open": return goes to that page's parent.
  void open_chain(std::span<const u16> chain) noexcept;
  // As the return button: up a page, closing the menu from the root.
  void back() noexcept { go_back(); }

 private:
  static bool is_selectable(const MenuItem& it) noexcept {
    if (std::holds_alternative<LabelData>(it.data) ||
        std::holds_alternative<HeadingData>(it.data)) {
      return false;
    }
    if (const auto* dv = std::get_if<DynamicValueData>(&it.data))
      return dv->selectable;
    return true;
  }

  // Rows of a page split into pinned-top / scrolled / pinned-bottom bands and how many scrolled
  // rows fit on screen.
  struct ScrollLayout {
    usize list_end = 0;
    usize scroll_start = 0;
    usize scroll_end = 0;
    usize scroll_count = 0;
    usize avail = 1;
  };
  ScrollLayout compute_scroll_layout(const MenuPage& p) const noexcept;
  void render_rows(render::TextPanel& out, i32 scale) const noexcept;
  // stack_ again from current_ and the parents.
  void rebuild_chain() noexcept;
  // The breadcrumb's rows and the most rows any hint of the page takes, in the grid's cells.
  struct Measured {
    usize title_rows = 0;  // (all zero, so the menu stays in .bss)
    usize hint_rows = 0;
    usize hint_w = 0;
    usize items_w = 0;
    usize wrap_w = 0;
    std::array<FixedString<65>, 3> crumb{};
  };
  Measured measure(const MenuPage& p) const noexcept;
  // measure(), again only for another page, when its items change, with a button held, or every
  // 30 frames (values that change by themselves).
  const Measured& measured(const MenuPage& p) const noexcept;

  void ensure_valid_cursor(MenuPage& p) noexcept;
  void update_scroll(MenuPage& p) noexcept;
  void move_cursor(int delta) noexcept;
  void adjust_item(int delta, bool big = false) noexcept;
  void activate_item() noexcept;
  void change(int delta, bool big) noexcept;
  void activate() noexcept;

  // The panel's rows that fit at the render thread's scale, else the grid's whole height.
  usize effective_visible_rows() const noexcept;

  FixedVec<MenuPage, kMaxMenuPages> pages_{};
  FixedVec<u16, kMaxMenuDepth> stack_{};
  u16 current_ = 0;
  bool open_ = false;
  bool select_held_ = false;
  bool select_used_as_mod_ = false;
  MenuEditFn edit_fn_{};
  // The row the edit is on: the cursor leaving it ends the edit.
  u16 edit_page_ = 0;
  usize edit_row_ = 0;
  std::string_view edit_hint_{};
  bool edit_alone_ = false;
  mutable Measured measured_{};
  mutable const MenuPage* measured_for_ = nullptr;
  mutable usize measured_n_ = 0;  // 0: none measured yet
  mutable u32 measured_age_ = 0;
  mutable u32 measured_key_ = 0;  // the breadcrumb's pages and the edit's hint measured with
  bool input_held_ = false;
};

MenuSystem& menu_system() noexcept;

}  // namespace gz::app
