#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>

#include "app/feature.hpp"
#include "core/containers.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "platform/memory.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

// The built-in watches. Their ids are saved in settings.ini (watch_list, watch_label_<id>): append
// only.
enum class BuiltinWatch : u8 {
  X = 0,
  Y,
  Z,
  Facing,
  MoveAngle,
  Speed,
  YSpeed,
  CameraAngle,
  CameraPitch,
  CameraDist,
  Input,
  Stick,
  Lag,
  Timer,
  Frame,
  Map,
  Airwall,
  JsHeight,
  Safety,
  SafetyFlags,
  TimeOfDay,
  DoorClose,   // "door closes": the door chosen in the actor browser: frames before it shuts
  Drown,       // "drown timer": the cucco, dog or horse chosen in the actor browser
  FadeOut,     // "fade timer"
  Respawn,     // "respawn in"
  DrownState,  // "drown state"
  RespawnX,    // where it's put back
  RespawnY,
  RespawnZ,
  VoidPhase,    // "void phase": the void check's 10-frame ray counter (0-9), lockable
  VoidedPhase,  // "voided phase": the void phase the frame Link last voided far from the ground
  Count,
};

inline constexpr usize kBuiltinWatchCount = std::to_underlying(BuiltinWatch::Count);
// A list entry's id: a built-in watch, or this for a memory watch.
inline constexpr i16 kWatchMemory = static_cast<i16>(kBuiltinWatchCount);
inline constexpr usize kWatchLabelMax = 12;
inline constexpr usize kWatchMax = 32;

// A memory watch's type: its size and how it's shown.
enum class WatchType : u8 {
  U8 = 0,
  S8,
  X8,
  U16,
  S16,
  X16,
  U32,
  S32,
  X32,
  F32,
  X64,
  Count,
  I8 = S8,
  I16 = S16,
  I32 = S32,
  Hex32 = X32,
  Hex64 = X64,
};

inline constexpr usize kWatchTypeCount = std::to_underlying(WatchType::Count);

// One watch of the list: a built-in one (each at most once) or a memory watch (at most one per
// address; not saved, since addresses change every time the game starts). All-zero by default so
// the list stays in .bss.
struct WatchEntry {
  i16 id = 0;      // BuiltinWatch, or kWatchMemory
  u8 type = 0;     // a memory watch's WatchType
  uptr addr = 0;   // a memory watch's address
  FixedString<kWatchLabelMax + 1> label{};  // the user's name for it, or ""
  bool hidden = false;   // kept in the list but not shown on screen
  bool locked = false;   // held at locked_value each frame (not saved)
  u8 locked_size = 0;    // bytes written each frame (1, 2, 4 or 8); 0 for the special locks
  u64 locked_value = 0;  // little-endian bytes captured when locked (or the clock's seconds)
};

// WatchesFeature's list, in a separate all-zero global so it stays in .bss (the feature has a
// vptr, which puts its whole object in .data).
struct WatchesStore {
  FixedVec<WatchEntry, kWatchMax> list{};
  std::array<u8, kBuiltinWatchCount> types{};  // each built-in watch's display type
};

class WatchesFeature final : public app::Feature {
 public:
  constexpr WatchesFeature() noexcept = default;

  std::string_view name() const noexcept override { return "watches"; }
  void on_init() noexcept override;
  void on_frame(bool menu_open) noexcept override;
  void on_ui_frame(render::UiFrame& ui) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;
  void on_settings(app::SettingsVisitor& v) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_timer(std::string_view args, StringSink& out) noexcept;
  bool remote_watch(std::string_view args, StringSink& out) noexcept;
  bool remote_watches(std::string_view args, StringSink& out) noexcept;

  // --- the list ---------------------------------------------------------------------------------
  usize count() const noexcept;
  const WatchEntry* entry(usize i) const noexcept;
  bool has(BuiltinWatch w) const noexcept;
  // A watch for an actor chosen in the actor browser (door closes, the drown watches): not kept in
  // settings.ini, since that actor is gone by the next start.
  static bool actor_bound(i32 id) noexcept;
  bool add(BuiltinWatch w) noexcept;                       // false if it's already there
  bool add_memory(uptr addr, WatchType type) noexcept;     // false if that address is watched
  void remove(usize i) noexcept;
  // The list from settings: the watches given (each once), then the jump height if missing.
  void set_list(std::span<const i32> ids) noexcept;
  void move(usize i, int dir) noexcept;                    // up (-1) or down (+1) the list
  void set_label(usize i, std::string_view label) noexcept;  // "": its own name again
  void set_hidden(usize i, bool hidden) noexcept;
  u32 version() const noexcept { return version_; }

  // An entry's label; its label as shown (a padlock after it while locked); its value; its display
  // types (none for a watch shown as text) and the current one.
  void entry_label(const WatchEntry& e, StringSink& out) const noexcept;
  void entry_display_label(const WatchEntry& e, StringSink& out) const noexcept;
  void entry_text(const WatchEntry& e, StringSink& out) noexcept;
  std::span<const std::string_view> entry_types(const WatchEntry& e, i32& current) const noexcept;
  void entry_set_type(usize i, i32 type) noexcept;
  static std::span<const std::string_view> type_names(i32 builtin) noexcept;
  void set_type(i32 builtin, i32 type) noexcept;
  i32 builtin_type(i32 builtin) const noexcept;
  // Where the value is in memory (the wrench opens debug > memory there), and its memory type.
  static bool entry_has_address(const WatchEntry& e) noexcept;
  bool entry_address(const WatchEntry& e, uptr& addr, WatchType& type) const noexcept;
  static bool entry_can_lock(const WatchEntry& e) noexcept;
  bool entry_is_locked(const WatchEntry& e) const noexcept;
  bool toggle_lock(usize i) noexcept;

  // A built-in watch's value, as its display type ("-" with none).
  void watch_text(BuiltinWatch w, StringSink& out) noexcept;

  // --- for the actor browser, drownview and debug > memory -----------------------------------
  bool builtin_enabled(BuiltinWatch id) const noexcept { return has(id); }
  void set_builtin_enabled(BuiltinWatch id, bool on) noexcept;
  bool add_watch(uptr addr, WatchType type, std::string_view /*label*/) noexcept {
    return add_memory(addr, type);
  }
  usize watch_count() const noexcept { return count(); }
  const WatchEntry* watch_at(usize i) const noexcept { return entry(i); }

  // --- the jump height ------------------------------------------------------------------------
  // [[link + 0x270] + 0x358] + 0x18E8, nullopt while a pointer is missing or it isn't aligned.
  static std::optional<uptr> js_height_address(uptr link_actor, platform::IMemory& mem) noexcept;
  static std::optional<f32> read_js_height(uptr link_actor, platform::IMemory& mem) noexcept;
  // Writes the float maximum once; false if the value can't be read and written.
  static bool reset_js_height(uptr link_actor, platform::IMemory& mem) noexcept;
  // "Max" for the float maximum (the value after a load or a reset), "%.9g" otherwise, "N/A"
  // when unread.
  static void format_js_height(std::optional<f32> height, StringSink& out) noexcept;

  // --- timer and lag counter ------------------------------------------------------------------
  void toggle_timer() noexcept;
  void reset_timer() noexcept;
  void reset_lag() noexcept { lag_started_ = false; }

  // --- settings -------------------------------------------------------------------------------
  // Places: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right, 4 top-centre,
  // 5 bottom-centre, 6 custom (x, y: the top-left corner, in thousandths of the picture).
  bool show_hud = true;
  bool freecam_show_watches = false;  // watches > show in free camera
  i32 watches_corner = 2;
  i32 watches_x = 30;
  i32 watches_y = 600;
  bool input_display_show = false;
  bool input_display_bg = true;
  bool input_display_lstick = true;
  bool input_display_rstick = true;
  bool input_display_buttons = true;
  i32 input_display_style = 1;   // 0 a row, 1 a controller, 2 minimal
  i32 input_display_size = 0;    // small, medium, large
  i32 input_display_attach = 0;  // off, above the watches, below them
  i32 input_display_corner = 2;
  i32 input_display_x = 30;
  i32 input_display_y = 800;

  // Shown while the menu is open, to be moved: set each frame by the move.
  bool watches_moving = false;
  bool input_moving = false;

 private:
  enum class Row : u8 { Other, Watch, ArrowUp, ArrowDown, Tools };

  void ensure_init() noexcept;
  void changed() noexcept { ++version_; }
  void command_input() noexcept;
  void apply_locks() noexcept;
  void measure_motion() noexcept;
  void timer_text(i32 type, StringSink& out) const noexcept;
  void lag_text(i32 type, StringSink& out) const noexcept;
  void fill_input_display(render::InputDisplayFrame& idf) const noexcept;

  void build_known_page() noexcept;
  void rebuild_page() noexcept;
  void build_page(app::MenuBuilder& m) noexcept;
  void sync_part() noexcept;
  i32 row_parts(const WatchEntry& e, std::span<i32> parts) const noexcept;
  i32 selected_part(usize index) const noexcept;
  void watch_row_text(usize index, StringSink& out) noexcept;
  bool cursor(i16& start, i16& len) noexcept;
  void watch_press(usize index) noexcept;
  void watch_move_row(usize index, int dir) noexcept;
  void set_part(int dir) noexcept;
  void tools_text(StringSink& out) const noexcept;
  // An address is being typed on the tools row (its edit still the menu's: B or closing ends it).
  bool typing_custom() const noexcept;
  void start_custom_watch() noexcept;
  bool custom_watch_edit() noexcept;
  void scroll(int dir) noexcept;
  void start_scroll(int dir) noexcept;
  void start_move(bool input) noexcept;
  bool move_panel(bool input, u32 held) noexcept;

  static WatchesStore& store() noexcept;

  bool ready_ = false;
  u32 version_ = 0;

  // timer and lag counter (gz's: lag = 60 Hz ticks of real time minus the game's frames)
  bool timer_running_ = false;
  u64 timer_total_ = 0;
  u64 timer_since_ = 0;
  u64 lag_start_tick_ = 0;
  u32 lag_start_frame_ = 0;
  bool lag_started_ = false;

  // speed measured from Link's drawn position
  Vec3 motion_last_pos_{};
  bool motion_known_ = false;
  u64 motion_last_tick_ = 0;
  f64 motion_speed_ = 0.0;
  f64 motion_vx_ = 0.0;
  f64 motion_vz_ = 0.0;

  // the menu
  u16 page_id_ = 0xFFFFu;
  u16 known_page_id_ = 0xFFFFu;
  u32 built_version_ = ~0u;
  i32 watch_top_ = 0;
  usize first_row_ = 0;
  usize tools_item_ = 0;
  std::array<Row, 64> rows_{};
  std::array<u8, 64> row_watch_{};
  i32 part_ = 0;
  usize last_cursor_ = ~usize{0};
  i32 select_row_ = -1;  // after a rebuild: the item to put the cursor on
  bool custom_editing_ = false;
  uptr custom_addr_ = 0;
  i32 custom_digit_ = 0;
  WatchType custom_type_ = WatchType::X32;
  i32 move_held_ = 0;
};

extern constinit WatchesFeature g_watches;
inline WatchesFeature& watches_feature() noexcept { return g_watches; }

}  // namespace gz::features
