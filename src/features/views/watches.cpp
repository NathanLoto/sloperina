#include "features/views/watches.hpp"
#include "features/debug/menu_keys.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

#include "app/binds.hpp"
#include "app/lang.hpp"
#include "app/remote.hpp"
#include "app/remote_args.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "app/ui/osk.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "features/debug/memview.hpp"
#include "features/link/levitate.hpp"
#include "features/link/lock.hpp"
#include "features/scene/timeofday.hpp"
#include "features/views/airwall.hpp"
#include "features/views/drownview.hpp"
#include "features/views/interactview.hpp"
#include "features/views/voidmap.hpp"
#include "game/camera.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "game/safety_mgr.hpp"
#include "game/world.hpp"
#include "platform/input.hpp"
#include "platform/log.hpp"
#include "platform/time.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

namespace {

constinit WatchesStore g_watches_store{};

using W = BuiltinWatch;

constexpr std::array<std::string_view, kBuiltinWatchCount> kLabels = {{
    "x",           "y",           "z",            "facing",      "move angle",  "speed",
    "y speed",     "camera angle", "camera pitch", "camera dist", "input",       "stick",
    "lag",         "timer",       "frame",        "map",         "air wall",    "jump height",
    "safety",      "safety flags", "time of day",  "door closes", "drown timer", "fade timer",
    "respawn in",  "drown state", "respawn x",    "respawn y",   "respawn z",   "void phase",
    "voided phase",
}};

constexpr std::array<W, 7> kDefaultList = {W::X, W::Y, W::Z, W::Facing, W::Speed, W::CameraAngle,
                                           W::JsHeight};

constexpr std::array<std::string_view, 7> kPlaceNames = {
    {"top-left", "top-right", "bottom-left", "bottom-right", "top-centre", "bottom-centre", "custom"}};
constexpr i32 kPlaces = 7;
constexpr i32 kPlaceCustom = 6;
constexpr std::array<std::string_view, 3> kInputStyles = {{"row", "controller", "minimal"}};
constexpr std::array<std::string_view, 3> kInputSizes = {{"small", "medium", "large"}};
constexpr std::array<std::string_view, 3> kAttachLabels = {{"off", "above watches", "below watches"}};

constexpr std::array<std::string_view, kWatchTypeCount> kMemoryTypeNames = {
    {"u8", "s8", "x8", "u16", "s16", "x16", "u32", "s32", "x32", "f32", "x64"}};
constexpr std::array<u8, kWatchTypeCount> kMemoryTypeSize = {{1, 1, 1, 2, 2, 2, 4, 4, 4, 4, 8}};

// --- display types (gz's watch types, per watch: what suits its value) -------------------------

enum Kind : u8 { kText, kFloat, kAngle, kCount, kTimer, kStick, kF32, kFlags, kClock };

constexpr std::array<Kind, kBuiltinWatchCount> kKindOf = {{
    kFloat, kFloat, kFloat, kAngle, kAngle, kFloat, kFloat, kAngle, kAngle, kFloat,  // x..camera dist
    kText,  kStick, kCount, kTimer, kCount, kText,  kText,  kF32,   kText,  kFlags,  // input..flags
    kClock, kText,  kText,  kText,  kText,  kText,  kFloat, kFloat, kFloat,          // tod..respawn z
    kCount, kCount,                                                                    // void phases
}};

// A float: decimal (f32), whole number (s32) or its bits (x32). An angle: degrees, the game's
// 16-bit angle (0x4000 = 90 degrees), the same signed, or radians. Flags: the bits, or a word for
// each one set. The clock: 24-hour, 12-hour, or its seconds.
enum : i32 { kFloatF32, kFloatS32, kFloatX32 };
enum : i32 { kAngleDeg, kAngleHex, kAngleS16, kAngleRad };
enum : i32 { kCountDec, kCountHex };
enum : i32 { kTimerMinSec, kTimerSec };
enum : i32 { kStickPercent, kStickRaw };
enum : i32 { kFlagsHex, kFlagsWords };
enum : i32 { kClock24h, kClock12h, kClockSec };

constexpr std::array<std::string_view, 3> kNamesFloat = {{"f32", "s32", "x32"}};
constexpr std::array<std::string_view, 4> kNamesAngle = {{"deg", "hex", "s16", "rad"}};
constexpr std::array<std::string_view, 2> kNamesCount = {{"dec", "hex"}};
constexpr std::array<std::string_view, 2> kNamesTimer = {{"m:s", "sec"}};
constexpr std::array<std::string_view, 2> kNamesStick = {{"%", "raw"}};
constexpr std::array<std::string_view, 2> kNamesFlags = {{"hex", "flags"}};
constexpr std::array<std::string_view, 3> kNamesClock = {{"24h", "12h", "sec"}};

constexpr i32 kWatchTypeMax = 15;  // a saved display type above this: 0
constexpr i32 kPosMax = 1000;      // custom positions: thousandths of the picture

constexpr f32 kDegreesPerRadian = 57.29577951f;
constexpr f32 kAngleUnitsPerTurn = 65536.0f;
constexpr i32 kStickMax = 32767;
constexpr u64 kLagTickHz = 60;

// Link and his camera: facing cos/sin, velocity (units a second); the
// camera's position, then look-at; the drawn position under the display object.
constexpr u32 kLinkFacingCos = 0x328;
constexpr u32 kLinkVelocity = 0x388;
constexpr u32 kCameraPos = 0x38;
constexpr u32 kCameraAt = 0x44;
constexpr u32 kDispPosition = 0x29C;

// Measured motion: a longer gap between frames (a pause, loading) isn't measured; a step over 5
// units in a frame is a warp; how far each frame moves the speed towards the new measurement;
// slower than this, the move angle is meaningless.
constexpr f64 kMotionMaxGapS = 0.2;
constexpr f64 kMotionMaxStepSq = 25.0;
constexpr f64 kMotionSmoothing = 0.35;
constexpr f64 kMotionMinSpeed = 0.05;

// The watches menu's list.
constexpr i32 kWatchRows = 5;  // watches shown at once; gz's arrows scroll the rest
enum Part : i32 { kRemove, kShow, kWrench, kLock, kLabel, kType, kUp, kDown };
constexpr usize kMaxRowParts = 8;
// Columns in a row: cross 0, checkbox 2, wrench 5, lock 7, label 9, type 22, value 30, arrows.
constexpr i32 kColShow = 2;
constexpr i32 kColWrench = 5;
constexpr i32 kColLock = 7;
constexpr i32 kColLabel = 9;
constexpr i32 kTypeW = 5;  // inner width of "< ... >" (fits "flags")
constexpr i32 kRowValueW = 12;
constexpr i32 kColValue = 30;
constexpr i32 kColUp = kColValue + kRowValueW + 1;
constexpr i32 kColDown = kColUp + 2;

// The tools row: the folder (known watches) and the + (custom watch).
enum Tool : i32 { kToolKnown, kToolCustom };
constexpr i32 kColToolCustom = 3;
constexpr i32 kColToolDigits = 6;
constexpr i32 kCustomDigits = 10;
constexpr i32 kCustomCancel = -1;
constexpr std::array<std::string_view, 2> kToolHints = {
    {"known watches: the built-in ones (L: open)",
     "custom watch: a memory address of your choosing (L: type it)"}};
constexpr std::string_view kCustomHint = "d-left/right: digit   d-up/down: change   L: add   B: cancel";
constexpr std::string_view kCancelHint = "L: cancel, no watch added";
constexpr std::string_view kRowHint = "d-left/right: pick a button   L: press it";

// gz's glyphs, drawn as icons in the menu's rows.
constexpr char kCheckOff = '\x01';
constexpr char kCheckOn = '\x02';
constexpr char kWideRest = '\x03';
constexpr char kIconRemove = '\x04';
constexpr char kIconFolder = '\x05';
constexpr char kIconWrench = '\x06';
constexpr char kIconUp = '\x07';
constexpr char kIconDown = '\x08';
constexpr char kIconAdd = '\x09';
constexpr char kIconLock = static_cast<char>(0x80);
constexpr char kIconUnlock = static_cast<char>(0x81);

constexpr std::array<std::pair<u32, std::string_view>, 16> kButtonNames = {{
    {app::btn::A, "A"},       {app::btn::B, "B"},         {app::btn::X, "X"},
    {app::btn::Y, "Y"},       {app::btn::L, "L"},         {app::btn::R, "R"},
    {app::btn::ZL, "ZL"},     {app::btn::ZR, "ZR"},       {app::btn::Plus, "+"},
    {app::btn::Minus, "-"},   {app::btn::L3, "L3"},       {app::btn::R3, "R3"},
    {app::btn::DUp, "Du"},    {app::btn::DDown, "Dd"},    {app::btn::DLeft, "Dl"},
    {app::btn::DRight, "Dr"},
}};

bool is_drown_watch(i32 id) noexcept {
  return id == static_cast<i32>(W::Drown) || id == static_cast<i32>(W::FadeOut) ||
         id == static_cast<i32>(W::Respawn) || id == static_cast<i32>(W::DrownState);
}

bool drownview_watch(i32 id) noexcept {
  return id == static_cast<i32>(W::DrownState) || id == static_cast<i32>(W::Drown) ||
         id == static_cast<i32>(W::FadeOut) || id == static_cast<i32>(W::Respawn) ||
         id == static_cast<i32>(W::RespawnX) || id == static_cast<i32>(W::RespawnY) ||
         id == static_cast<i32>(W::RespawnZ);
}

template <typename... Args>
void putf(StringSink& out, const char* fmt, Args... args) noexcept {
  std::array<char, 96> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), fmt, args...);
  if (n > 0)
    out.append({buf.data(), std::min(static_cast<usize>(n), buf.size() - 1)});
}

f32 direction_degrees(f32 y, f32 x) noexcept {
  const f32 angle = std::atan2(y, x) * kDegreesPerRadian;
  return angle < 0.0f ? angle + 360.0f : angle;
}

void float_text(f32 value, i32 type, StringSink& out) noexcept {
  if (type == kFloatS32) {
    putf(out, "%d", static_cast<int>(value < 0 ? value - 0.5f : value + 0.5f));
  } else if (type == kFloatX32) {
    putf(out, "0x%08x", static_cast<unsigned>(std::bit_cast<u32>(value)));
  } else {
    putf(out, "%.2f", static_cast<double>(value));
  }
}

void angle_text(f32 degrees, i32 type, StringSink& out) noexcept {
  const int binary =
      static_cast<int>(degrees / 360.0f * kAngleUnitsPerTurn + (degrees < 0 ? -0.5f : 0.5f));
  switch (type) {
    case kAngleHex:
      putf(out, "0x%04x", static_cast<unsigned>(binary & 0xFFFF));
      break;
    case kAngleS16:
      putf(out, "%d", static_cast<int>(static_cast<i16>(binary & 0xFFFF)));
      break;
    case kAngleRad:
      putf(out, "%.3f", static_cast<double>(degrees / kDegreesPerRadian));
      break;
    default:
      putf(out, "%.1f", static_cast<double>(degrees));
      break;
  }
}

void count_text(i64 count, i32 type, StringSink& out) noexcept {
  if (type == kCountHex)
    putf(out, "0x%x", static_cast<unsigned>(static_cast<u32>(count)));
  else
    putf(out, "%lld", static_cast<long long>(count));
}

// The buttons held, by name ("." for none).
void input_text(StringSink& out) noexcept {
  const u32 held = platform::npad_input().held();
  bool any = false;
  for (const auto& [bit, name] : kButtonNames) {
    if (!(held & bit))
      continue;
    if (any)
      out.push_back(' ');
    out.append(name);
    any = true;
  }
  if (!any)
    out.push_back('.');
}

void stick_text(i32 type, StringSink& out) noexcept {
  const auto st = platform::npad_input().sticks();
  if (type == kStickRaw)
    putf(out, "%+6d %+6d", static_cast<int>(st.lx), static_cast<int>(st.ly));
  else
    putf(out, "%+4d %+4d", static_cast<int>(st.lx * 100 / kStickMax),
         static_cast<int>(st.ly * 100 / kStickMax));
}

// Link's facing cos/sin and velocity, read together.
bool link_motion(f32& facing_cos, f32& facing_sin, Vec3& velocity) noexcept {
  const auto& env = game::active_env();
  const uptr link = game::link_actor();
  if (!env || !link ||
      !env.mem->is_mapped(link + kLinkFacingCos, kLinkVelocity + 12 - kLinkFacingCos,
                          platform::MemPerm::Read))
    return false;
  std::array<f32, (kLinkVelocity + 12 - kLinkFacingCos) / 4> f{};
  if (!env.mem->read_bytes(link + kLinkFacingCos, bytes_of(f)))
    return false;
  facing_cos = f[0];
  facing_sin = f[(0x330 - kLinkFacingCos) / 4];
  constexpr usize v = (kLinkVelocity - kLinkFacingCos) / 4;
  velocity = {f[v], f[v + 1], f[v + 2]};
  return true;
}

bool camera_look(Vec3& pos, Vec3& at) noexcept {
  const auto& env = game::active_env();
  const uptr cam = game::active_camera();
  if (!env || !cam ||
      !env.mem->is_mapped(cam + kCameraPos, kCameraAt + 12 - kCameraPos, platform::MemPerm::Read))
    return false;
  const auto p = env.read_opt<Vec3>(cam + kCameraPos);
  const auto a = env.read_opt<Vec3>(cam + kCameraAt);
  if (!p || !a)
    return false;
  pos = *p;
  at = *a;
  return true;
}

std::optional<game::SafetyState> safety_state() noexcept {
  const auto& env = game::active_env();
  if (!env)
    return std::nullopt;
  return game::read_safety_state(*env.mem, env.main_base, *env.build);
}

u64 f32_bits(f32 f) noexcept { return std::bit_cast<u32>(f); }

f32 bits_f32(u64 b) noexcept { return std::bit_cast<f32>(static_cast<u32>(b)); }

// The renderer's place for one of ours (the same numbering); a custom place's x/y are thousandths.
render::PanelCorner panel_corner(i32 place) noexcept {
  return place >= 0 && place < kPlaces ? static_cast<render::PanelCorner>(place)
                                       : render::PanelCorner::BottomLeft;
}

}  // namespace

constinit WatchesFeature g_watches{};
WatchesStore& WatchesFeature::store() noexcept { return g_watches_store; }

// --- the list -----------------------------------------------------------------------------------

void WatchesFeature::ensure_init() noexcept {
  if (ready_)
    return;
  ready_ = true;
  store().list.clear();
  for (const W w : kDefaultList)
    (void)store().list.push_back(WatchEntry{.id = static_cast<i16>(w)});
  changed();
}

void WatchesFeature::on_init() noexcept { ensure_init(); }

usize WatchesFeature::count() const noexcept { return store().list.size(); }

const WatchEntry* WatchesFeature::entry(usize i) const noexcept {
  return i < store().list.size() ? &store().list[i] : nullptr;
}

bool WatchesFeature::actor_bound(i32 id) noexcept {
  return id == static_cast<i32>(W::DoorClose) || drownview_watch(id);
}

bool WatchesFeature::has(W w) const noexcept {
  for (const auto& e : store().list)
    if (e.id == static_cast<i16>(w))
      return true;
  return false;
}

bool WatchesFeature::add(W w) noexcept {
  ensure_init();
  if (static_cast<usize>(w) >= kBuiltinWatchCount || has(w) || store().list.full())
    return false;
  (void)store().list.push_back(WatchEntry{.id = static_cast<i16>(w)});
  changed();
  return true;
}

bool WatchesFeature::add_memory(uptr addr, WatchType type) noexcept {
  ensure_init();
  if (std::ranges::any_of(store().list,
                          [addr](const WatchEntry& e) { return e.id == kWatchMemory && e.addr == addr; }))
    return false;
  if (store().list.full() || static_cast<usize>(type) >= kWatchTypeCount)
    return false;
  (void)store().list.push_back(
      WatchEntry{.id = kWatchMemory, .type = static_cast<u8>(type), .addr = addr});
  changed();
  return true;
}

void WatchesFeature::remove(usize i) noexcept {
  if (i >= store().list.size())
    return;
  store().list.remove_at(i);
  changed();
}

void WatchesFeature::set_list(std::span<const i32> ids) noexcept {
  ready_ = true;
  store().list.clear();
  for (const i32 id : ids)
    if (id >= 0 && static_cast<usize>(id) < kBuiltinWatchCount && !has(static_cast<W>(id)) &&
        !store().list.full())
      (void)store().list.push_back(WatchEntry{.id = static_cast<i16>(id)});
  // The jump height is always in the list, old settings included; hide it to keep it off.
  (void)add(W::JsHeight);
  changed();
}

void WatchesFeature::move(usize i, int dir) noexcept {
  const i64 other = static_cast<i64>(i) + dir;
  if (i >= store().list.size() || other < 0 || other >= static_cast<i64>(store().list.size()))
    return;
  std::swap(store().list[i], store().list[static_cast<usize>(other)]);
  changed();
}

void WatchesFeature::set_hidden(usize i, bool hidden) noexcept {
  if (i >= store().list.size())
    return;
  store().list[i].hidden = hidden;
  changed();
}

void WatchesFeature::set_label(usize i, std::string_view label) noexcept {
  if (i >= store().list.size())
    return;
  store().list[i].label.assign(sv_slice(label, 0, kWatchLabelMax));
  changed();
}

void WatchesFeature::set_builtin_enabled(W id, bool on) noexcept {
  if (on) {
    (void)add(id);
    return;
  }
  for (usize i = 0; i < store().list.size();)
    if (store().list[i].id == static_cast<i16>(id))
      remove(i);
    else
      ++i;
}

// --- display types ------------------------------------------------------------------------------

std::span<const std::string_view> WatchesFeature::type_names(i32 builtin) noexcept {
  if (builtin < 0 || static_cast<usize>(builtin) >= kBuiltinWatchCount)
    return {};
  switch (kKindOf[static_cast<usize>(builtin)]) {
    case kF32:
      return std::span(kNamesFloat).first(1);  // f32 only: the float maximum can't be an s32
    case kFloat:
      return kNamesFloat;
    case kAngle:
      return kNamesAngle;
    case kCount:
      return kNamesCount;
    case kTimer:
      return kNamesTimer;
    case kStick:
      return kNamesStick;
    case kFlags:
      return kNamesFlags;
    case kClock:
      return kNamesClock;
    default:
      return {};
  }
}

void WatchesFeature::set_type(i32 builtin, i32 type) noexcept {
  const usize n = type_names(builtin).size();
  if (n > 0) {
    store().types[static_cast<usize>(builtin)] = static_cast<u8>(type < 0 ? 0 : type % static_cast<i32>(n));
    changed();
  }
}

// The watch's display type, or 0 (the first) with none or out of range.
i32 WatchesFeature::builtin_type(i32 builtin) const noexcept {
  const usize n = type_names(builtin).size();
  return n && store().types[static_cast<usize>(builtin)] < n ? store().types[static_cast<usize>(builtin)] : 0;
}

std::span<const std::string_view> WatchesFeature::entry_types(const WatchEntry& e,
                                                              i32& current) const noexcept {
  if (e.id == kWatchMemory) {
    current = e.type;
    return kMemoryTypeNames;
  }
  const auto names = type_names(e.id);
  current = names.empty() ? 0 : store().types[static_cast<usize>(e.id)] % static_cast<i32>(names.size());
  return names;
}

void WatchesFeature::entry_set_type(usize i, i32 type) noexcept {
  if (i >= store().list.size())
    return;
  WatchEntry& e = store().list[i];
  if (e.id != kWatchMemory) {
    set_type(e.id, type);
    return;
  }
  constexpr i32 n = static_cast<i32>(kWatchTypeCount);
  e.type = static_cast<u8>((type % n + n) % n);
  if (e.locked) {
    // a locked watch holds what's there now, at its new size
    const auto& env = game::active_env();
    const u8 size = kMemoryTypeSize[e.type];
    u64 val = 0;
    if (env && env.mem->is_mapped(e.addr, size, platform::MemPerm::ReadWrite) &&
        env.mem->read_bytes(e.addr, {reinterpret_cast<u8*>(&val), size})) {
      e.locked_size = size;
      e.locked_value = val;
    } else {
      e.locked = false;
      e.locked_size = 0;
    }
  }
  changed();
}

// --- the jump height ----------------------------------------------------------------------------

std::optional<uptr> WatchesFeature::js_height_address(uptr link_actor,
                                                      platform::IMemory& mem) noexcept {
  // Both pointers resolved afresh, after scene changes too; the additions guarded so a corrupt
  // pointer can't wrap round to another mapping.
  uptr p = link_actor;
  for (const u32 off : {game::off::kActorComponents, game::off::kCompPlayer}) {
    if (!p || p > std::numeric_limits<uptr>::max() - off || ((p + off) & 7u))
      return std::nullopt;
    p = mem.read<uptr>(p + off).value_or(0);
  }
  if (!p || p > std::numeric_limits<uptr>::max() - game::off::kPlayerJsHeight)
    return std::nullopt;
  return p + game::off::kPlayerJsHeight;
}

std::optional<f32> WatchesFeature::read_js_height(uptr link_actor,
                                                  platform::IMemory& mem) noexcept {
  const auto addr = js_height_address(link_actor, mem);
  if (!addr || (*addr & 3u))
    return std::nullopt;
  return to_optional(mem.read<f32>(*addr));
}

bool WatchesFeature::reset_js_height(uptr link_actor, platform::IMemory& mem) noexcept {
  const auto addr = js_height_address(link_actor, mem);
  if (!addr || (*addr & 3u) || !mem.is_mapped(*addr, 4, platform::MemPerm::ReadWrite))
    return false;
  return mem.write<f32>(*addr, std::numeric_limits<f32>::max()).has_value();
}

void WatchesFeature::format_js_height(std::optional<f32> height, StringSink& out) noexcept {
  if (!height)
    out.cat("N/A");
  else if (*height == std::numeric_limits<f32>::max())
    out.append(app::tr("Max"));
  else
    putf(out, "%.9g", static_cast<double>(*height));
}

// --- timer and lag counter ----------------------------------------------------------------------

void WatchesFeature::toggle_timer() noexcept {
  const u64 now = platform::monotonic_ticks();
  if (timer_running_)
    timer_total_ += now - timer_since_;
  timer_running_ = !timer_running_;
  timer_since_ = now;
}

void WatchesFeature::reset_timer() noexcept {
  timer_total_ = 0;
  timer_since_ = platform::monotonic_ticks();
}

void WatchesFeature::timer_text(i32 type, StringSink& out) const noexcept {
  const u64 freq = platform::tick_frequency();
  const u64 ticks = timer_total_ + (timer_running_ ? platform::monotonic_ticks() - timer_since_ : 0);
  const u64 ms = freq ? ticks * 1000 / freq : 0;
  const char* stopped = timer_running_ ? "" : " (stopped)";
  if (type == kTimerSec)
    putf(out, "%u.%03u%s", static_cast<unsigned>(ms / 1000), static_cast<unsigned>(ms % 1000), stopped);
  else
    putf(out, "%u:%02u.%03u%s", static_cast<unsigned>(ms / 60000),
         static_cast<unsigned>(ms / 1000 % 60), static_cast<unsigned>(ms % 1000), stopped);
}

// 60 Hz ticks of real time since the counter started, minus the game's frames.
void WatchesFeature::lag_text(i32 type, StringSink& out) const noexcept {
  const u64 freq = platform::tick_frequency();
  const u64 ticks = platform::monotonic_ticks() - lag_start_tick_;
  const i64 real_frames = freq ? static_cast<i64>(ticks * kLagTickHz / freq) : 0;
  const i64 game_frames = static_cast<i64>(game::frame_counter() - lag_start_frame_);
  count_text(real_frames - game_frames, type, out);
}

// Speed from how far Link's drawn position moves each frame, not the game's own velocity, so it
// includes whatever else moves him (2x speed, levitate); smoothed a little.
void WatchesFeature::measure_motion() noexcept {
  const u64 now = platform::monotonic_ticks();
  const auto pos = game::link_drawn_pos();
  if (!pos) {
    motion_known_ = false;
    return;
  }
  if (motion_known_) {
    const u64 freq = platform::tick_frequency();
    const f64 dt = freq ? static_cast<f64>(now - motion_last_tick_) / static_cast<f64>(freq) : 0.0;
    const f64 dx = pos->x - motion_last_pos_.x;
    const f64 dz = pos->z - motion_last_pos_.z;
    if (dt > 0 && dt < kMotionMaxGapS && dx * dx + dz * dz < kMotionMaxStepSq) {
      motion_vx_ += kMotionSmoothing * (dx / dt - motion_vx_);
      motion_vz_ += kMotionSmoothing * (dz / dt - motion_vz_);
      motion_speed_ = std::hypot(static_cast<f32>(motion_vx_), static_cast<f32>(motion_vz_));
    }
  }
  motion_last_pos_ = *pos;
  motion_last_tick_ = now;
  motion_known_ = true;
}

// --- values -------------------------------------------------------------------------------------

void WatchesFeature::watch_text(W w, StringSink& out) noexcept {
  const usize before = out.size();
  const i32 type = builtin_type(static_cast<i32>(w));
  Vec3 velocity{}, cam_pos{}, cam_at{};
  f32 facing_cos = 0.0f, facing_sin = 0.0f;
  switch (w) {
    case W::X:
    case W::Y:
    case W::Z:
      if (const auto pos = game::link_drawn_pos())
        float_text(w == W::X ? pos->x : (w == W::Y ? pos->y : pos->z), type, out);
      break;
    case W::Facing:
      if (link_motion(facing_cos, facing_sin, velocity))
        angle_text(direction_degrees(facing_sin, facing_cos), type, out);
      break;
    case W::MoveAngle:
      if (motion_known_ && motion_speed_ > kMotionMinSpeed)
        angle_text(direction_degrees(static_cast<f32>(motion_vx_), static_cast<f32>(motion_vz_)),
                   type, out);
      break;
    case W::Speed:
      if (motion_known_)
        float_text(static_cast<f32>(motion_speed_), type, out);
      break;
    case W::YSpeed:
      if (link_motion(facing_cos, facing_sin, velocity))
        float_text(velocity.y, type, out);
      break;
    case W::CameraAngle:
      if (camera_look(cam_pos, cam_at))
        angle_text(direction_degrees(cam_at.x - cam_pos.x, cam_at.z - cam_pos.z), type, out);
      break;
    case W::CameraPitch:
      if (camera_look(cam_pos, cam_at)) {
        const f32 rise = cam_at.y - cam_pos.y;
        const f32 run = std::hypot(cam_at.x - cam_pos.x, cam_at.z - cam_pos.z);
        angle_text(std::atan2(rise, run) * kDegreesPerRadian, type, out);
      }
      break;
    case W::CameraDist:
      if (camera_look(cam_pos, cam_at)) {
        if (const auto pos = game::link_drawn_pos()) {
          const f32 dx = cam_pos.x - pos->x, dy = cam_pos.y - pos->y, dz = cam_pos.z - pos->z;
          float_text(fast_sqrtf(dx * dx + dy * dy + dz * dz), type, out);
        }
      }
      break;
    case W::Input:
      input_text(out);
      break;
    case W::Stick:
      stick_text(type, out);
      break;
    case W::Lag:
      if (lag_started_)
        lag_text(type, out);
      break;
    case W::Timer:
      timer_text(type, out);
      break;
    case W::Frame:
      count_text(game::frame_counter(), type, out);
      break;
    case W::Map:
      if (auto gd = game::active_gamedata(); gd.has_value())
        if (const auto map = gd->get_str(game::field::kCurrentMap))
          out.append(map->view());
      break;
    case W::Airwall:
      airwall_feature().link_text(out);
      break;
    case W::DoorClose:
      interactview_feature().door_text(out);
      break;
    case W::Drown:
      drownview_feature().text(kDwDrown, out);
      break;
    case W::FadeOut:
      drownview_feature().text(kDwFade, out);
      break;
    case W::Respawn:
      drownview_feature().text(kDwRespawn, out);
      break;
    case W::DrownState:
      drownview_feature().text(kDwState, out);
      break;
    case W::RespawnX:
    case W::RespawnY:
    case W::RespawnZ: {
      Vec3 at{};
      if (!drownview_feature().respawn_point(at))
        break;
      const f32 v = w == W::RespawnX ? at.x : (w == W::RespawnY ? at.y : at.z);
      if (type == kFloatF32)  // one more place than Link's x/y/z
        putf(out, "%.3f", static_cast<double>(v));
      else
        float_text(v, type, out);
      break;
    }
    case W::VoidPhase: {
      const auto& env = game::active_env();
      uptr a = 0;
      WatchType t = WatchType::S32;
      const auto v = env && entry_address(WatchEntry{.id = static_cast<i16>(W::VoidPhase)}, a, t)
                         ? env.read_opt<i32>(a)
                         : std::nullopt;
      if (v)
        count_text(*v, type, out);
      else
        out.cat("N/A");
      break;
    }
    case W::VoidedPhase: {
      const i32 v = voidmap_feature().voided_phase();
      if (v >= 0)
        count_text(v, type, out);
      else
        out.cat("-");
      break;
    }
    case W::JsHeight: {
      const auto& env = game::active_env();
      format_js_height(env ? read_js_height(game::link_actor(), *env.mem) : std::nullopt, out);
      break;
    }
    case W::Safety:
    case W::SafetyFlags: {
      const auto s = safety_state();
      if (!s) {
        out.cat("N/A");
      } else if (w == W::Safety) {  // the setting applied: its name, or its hash if not a known one
        const auto name = game::safety_setting_name(s->name_hash);
        if (!name.empty())
          out.append(name);
        else
          putf(out, "0x%08x", static_cast<unsigned>(s->name_hash));
      } else if (type == kFlagsWords) {
        game::safety_flags_text(s->flags, out);
      } else {
        putf(out, "0x%04x", static_cast<unsigned>(s->flags.raw()));
      }
      break;
    }
    case W::TimeOfDay: {
      const auto t = game::world_time_seconds();
      if (!t)
        out.cat("N/A");
      else if (type == kClockSec)
        putf(out, "%u", static_cast<unsigned>(*t));
      else if (type == kClock12h)
        putf(out, "%u:%02u %s", static_cast<unsigned>((*t / 3600 + 11) % 12 + 1),
             static_cast<unsigned>(*t / 60 % 60), *t < 12 * 3600 ? "AM" : "PM");
      else
        putf(out, "%02u:%02u", static_cast<unsigned>(*t / 3600), static_cast<unsigned>(*t / 60 % 60));
      break;
    }
    default:
      break;
  }
  if (out.size() == before)
    out.push_back('-');
}

void WatchesFeature::entry_label(const WatchEntry& e, StringSink& out) const noexcept {
  if (!e.label.empty())
    out.append(e.label.view());
  else if (e.id == kWatchMemory)
    putf(out, "%010lx", static_cast<unsigned long>(e.addr));
  else if (e.id >= 0 && static_cast<usize>(e.id) < kBuiltinWatchCount)
    out.append(app::tr(kLabels[static_cast<usize>(e.id)]));
}

// The label column is 12 cells: the padlock a space after the label, or right after one of 11,
// the label cut to fit.
void WatchesFeature::entry_display_label(const WatchEntry& e, StringSink& out) const noexcept {
  std::array<char, 48> buf{};
  StringSink label(buf);
  entry_label(e, label);
  if (!entry_is_locked(e)) {
    out.append(label.view());
    return;
  }
  const usize n = std::min(label.view().size(), kWatchLabelMax - 1);
  out.append(sv_slice(label.view(), 0, n));
  if (n < kWatchLabelMax - 1)
    out.push_back(' ');
  out.push_back(kIconLock);
}

void WatchesFeature::entry_text(const WatchEntry& e, StringSink& out) noexcept {
  if (e.id != kWatchMemory) {
    watch_text(static_cast<W>(e.id), out);
    return;
  }
  // gz's watch: the value at the address, as its type; "-" if it isn't readable
  const usize type = e.type < kWatchTypeCount ? e.type : std::to_underlying(WatchType::X8);
  const u8 size = kMemoryTypeSize[type];
  const auto& env = game::active_env();
  u64 value = 0;
  if (!env || !env.mem->is_mapped(e.addr, size, platform::MemPerm::Read) ||
      !env.mem->read_bytes(e.addr, {reinterpret_cast<u8*>(&value), size})) {
    out.push_back('-');
    return;
  }
  switch (static_cast<WatchType>(type)) {
    case WatchType::U8:
    case WatchType::U16:
    case WatchType::U32:
      putf(out, "%llu", static_cast<unsigned long long>(value));
      break;
    case WatchType::S8:
      putf(out, "%d", static_cast<int>(static_cast<i8>(value)));
      break;
    case WatchType::S16:
      putf(out, "%d", static_cast<int>(static_cast<i16>(value)));
      break;
    case WatchType::S32:
      putf(out, "%d", static_cast<int>(static_cast<i32>(value)));
      break;
    case WatchType::X8:
      putf(out, "0x%02x", static_cast<unsigned>(value));
      break;
    case WatchType::X16:
      putf(out, "0x%04x", static_cast<unsigned>(value));
      break;
    case WatchType::X32:
      putf(out, "0x%08x", static_cast<unsigned>(value));
      break;
    case WatchType::F32:
      putf(out, "%g", static_cast<double>(bits_f32(value)));
      break;
    default:
      putf(out, "0x%010llx", static_cast<unsigned long long>(value));
      break;
  }
}

// --- addresses and locks ------------------------------------------------------------------------

bool WatchesFeature::entry_has_address(const WatchEntry& e) noexcept {
  if (e.id == kWatchMemory)
    return true;
  switch (static_cast<W>(e.id)) {
    case W::X: case W::Y: case W::Z: case W::Facing: case W::MoveAngle: case W::Speed:
    case W::YSpeed: case W::CameraAngle: case W::CameraPitch: case W::CameraDist: case W::Frame:
    case W::Map: case W::JsHeight: case W::Safety: case W::SafetyFlags: case W::TimeOfDay:
    case W::DoorClose: case W::Drown: case W::FadeOut: case W::Respawn: case W::DrownState:
    case W::VoidPhase:
      return true;
    default:
      return false;
  }
}

bool WatchesFeature::entry_can_lock(const WatchEntry& e) noexcept {
  if (e.id == kWatchMemory)
    return true;
  switch (static_cast<W>(e.id)) {
    case W::X: case W::Y: case W::Z: case W::Facing: case W::YSpeed: case W::Frame:
    case W::JsHeight: case W::Safety: case W::SafetyFlags: case W::TimeOfDay: case W::DoorClose:
    case W::Drown: case W::FadeOut: case W::Respawn: case W::DrownState: case W::VoidPhase:
      return true;
    default:
      return false;
  }
}

bool WatchesFeature::entry_is_locked(const WatchEntry& e) const noexcept {
  auto& lock = lock_feature();
  switch (e.id) {
    case static_cast<i16>(W::X):
      return lock.lock_x;
    case static_cast<i16>(W::Y):
      return lock.lock_y;
    case static_cast<i16>(W::Z):
      return lock.lock_z;
    default:
      break;
  }
  if (is_drown_watch(e.id))
    return drownview_feature().is_locked();
  return e.locked;
}

bool WatchesFeature::entry_address(const WatchEntry& e, uptr& addr, WatchType& type) const noexcept {
  const auto& env = game::active_env();
  uptr found = 0;
  type = WatchType::F32;
  if (e.id == kWatchMemory) {
    addr = e.addr;
    type = static_cast<WatchType>(e.type < kWatchTypeCount ? e.type : 0);
    return addr != 0;
  }
  if (!env)
    return false;
  const uptr link = game::link_actor();
  switch (static_cast<W>(e.id)) {
    case W::X:
    case W::Y:
    case W::Z:  // the drawn position (link_drawn_pos)
      if (const auto disp = env.follow_main(env.build->disp_ptr, {0, 0}))
        found = *disp + kDispPosition + static_cast<uptr>(e.id - static_cast<i16>(W::X)) * 4u;
      break;
    case W::Facing:  // cos, then sin
      found = link ? link + kLinkFacingCos : 0;
      break;
    case W::MoveAngle:
    case W::Speed:  // velocity (vx, vy, vz)
      found = link ? link + kLinkVelocity : 0;
      break;
    case W::YSpeed:
      found = link ? link + kLinkVelocity + 4 : 0;
      break;
    case W::CameraAngle:
    case W::CameraPitch:
    case W::CameraDist: {  // position, then look-at
      const uptr cam = game::active_camera();
      found = cam ? cam + kCameraPos : 0;
      break;
    }
    case W::Frame:
      found = env.build->frame_counter ? env.main_base + env.build->frame_counter : 0;
      type = WatchType::U32;
      break;
    case W::Map:
      if (const auto gd = game::active_gamedata())
        found = gd->str_addr(game::field::kCurrentMap.hash).value_or(0);
      type = WatchType::X8;
      break;
    case W::JsHeight:
      if (const auto a = js_height_address(link, *env.mem);
          a && !(*a & 3u) && env.mem->is_mapped(*a, 4, platform::MemPerm::Read))
        found = *a;
      break;
    case W::VoidPhase:  // [[link + 0x270] + kCompProbe] + kProbeCPhase, an s32
      if (const auto probe = link ? env.follow(link, {game::off::kActorComponents, game::off::kCompProbe})
                                  : std::nullopt;
          probe && game::aligned_ptr(*probe) &&
          env.mem->is_mapped(*probe + game::off::kProbeCPhase, 4, platform::MemPerm::Read))
        found = *probe + game::off::kProbeCPhase;
      type = WatchType::S32;
      break;
    case W::Safety:
    case W::SafetyFlags:  // the setting's name hash (u32), the flags (u16)
      if (const auto a = game::safety_addresses())
        found = e.id == static_cast<i16>(W::Safety) ? a->name_hash_addr : a->flags_addr;
      type = e.id == static_cast<i16>(W::Safety) ? WatchType::X32 : WatchType::X16;
      break;
    case W::TimeOfDay:
      found = timeofday_feature().time_address();
      type = WatchType::X32;
      break;
    case W::DoorClose:
      found = interactview_feature().door_close_address().value_or(0);
      break;
    case W::Drown:
    case W::FadeOut:
    case W::Respawn:
    case W::DrownState: {
      bool is_f32 = true;
      if (!drownview_feature().address(found, is_f32))
        found = 0;
      type = is_f32 ? WatchType::F32 : WatchType::X64;
      break;
    }
    default:
      return false;
  }
  addr = found;
  return found != 0;
}

bool WatchesFeature::toggle_lock(usize i) noexcept {
  if (i >= store().list.size())
    return false;
  WatchEntry& e = store().list[i];
  if (!entry_can_lock(e))
    return false;
  auto& lock = lock_feature();
  if (e.id >= static_cast<i16>(W::X) && e.id <= static_cast<i16>(W::Z)) {
    if (!lock.available())
      return false;
    bool& axis = e.id == static_cast<i16>(W::X) ? lock.lock_x
                 : e.id == static_cast<i16>(W::Y) ? lock.lock_y
                                                  : lock.lock_z;
    axis = !axis;
    return true;
  }
  if (is_drown_watch(e.id))
    return drownview_feature().lock_set(!drownview_feature().is_locked());
  if (e.locked) {
    e.locked = false;
    e.locked_size = 0;
    return true;
  }
  const uptr link = game::link_actor();
  if (e.id == static_cast<i16>(W::TimeOfDay)) {
    const auto t = game::world_time_seconds();
    if (!t)
      return false;
    e.locked_size = 0;
    e.locked_value = *t;
    e.locked = true;
    return true;
  }
  if (e.id == static_cast<i16>(W::Facing)) {
    const auto f = game::link_facing();
    if (!f)
      return false;
    e.locked_size = 0;
    e.locked_value = f32_bits(std::atan2(static_cast<f32>(f->fx), static_cast<f32>(f->fz)));
    e.locked = true;
    return true;
  }
  if (e.id == static_cast<i16>(W::YSpeed)) {
    const auto v = link ? game::cct_velocity(link) : std::nullopt;
    if (!v)
      return false;
    e.locked_size = 0;
    e.locked_value = f32_bits(v->y);
    e.locked = true;
    return true;
  }
  const auto& env = game::active_env();
  uptr addr = 0;
  WatchType type = WatchType::F32;
  if (!env || !entry_address(e, addr, type))
    return false;
  const u8 size = static_cast<usize>(type) < kWatchTypeCount ? kMemoryTypeSize[static_cast<usize>(type)] : 0;
  u64 val = 0;
  if (!size || !env.mem->is_mapped(addr, size, platform::MemPerm::ReadWrite) ||
      !env.mem->read_bytes(addr, {reinterpret_cast<u8*>(&val), size}))
    return false;
  e.locked_size = size;
  e.locked_value = val;
  e.locked = true;
  return true;
}

// Each locked watch's value held, whether shown or not.
void WatchesFeature::apply_locks() noexcept {
  const auto& env = game::active_env();
  for (const WatchEntry& e : store().list) {
    if (!e.locked)
      continue;
    if (e.id == static_cast<i16>(W::TimeOfDay)) {
      const auto now = game::world_time_seconds();
      if (now && *now != static_cast<u32>(e.locked_value))
        (void)game::set_world_time_seconds(static_cast<u32>(e.locked_value));
      continue;
    }
    if (e.id == static_cast<i16>(W::Facing)) {
      if (const auto f = game::link_facing()) {
        f64 turn = static_cast<f64>(bits_f32(e.locked_value)) -
                   static_cast<f64>(std::atan2(static_cast<f32>(f->fx), static_cast<f32>(f->fz)));
        constexpr f64 kPiD = 3.14159265358979;
        if (turn > kPiD)
          turn -= 2 * kPiD;
        else if (turn < -kPiD)
          turn += 2 * kPiD;
        if (turn > 1e-4 || turn < -1e-4)
          (void)levitate_feature().record_turn(turn);
      }
      continue;
    }
    if (e.id == static_cast<i16>(W::YSpeed)) {
      if (const uptr link = game::link_actor())
        (void)game::cct_set_vertical_velocity(link, bits_f32(e.locked_value));
      continue;
    }
    if (!e.locked_size || e.locked_size > sizeof(e.locked_value) || !env)
      continue;
    uptr addr = 0;
    WatchType type = WatchType::F32;
    u64 value = e.locked_value;
    if (e.id == static_cast<i16>(W::VoidPhase)) {  // 0..9 only: the game casts from phase + 1
      const i32 v = std::clamp(static_cast<i32>(static_cast<u32>(value)), 0, 9);
      value = static_cast<u32>(v);
    }
    if (entry_address(e, addr, type) &&
        env.mem->is_mapped(addr, e.locked_size, platform::MemPerm::ReadWrite))
      (void)env.mem->write_bytes(addr, {reinterpret_cast<const u8*>(&value), e.locked_size});
  }
}

// --- frame --------------------------------------------------------------------------------------

// gz's commands while the menu is closed, one a frame in this order.
void WatchesFeature::command_input() noexcept {
  auto& b = app::binds();
  if (b.triggered(app::Command::Timer)) {
    toggle_timer();
    render::post_notice("timer started/stopped");
  } else if (b.triggered(app::Command::ResetTimer)) {
    reset_timer();
    render::post_notice("timer reset");
  } else if (b.triggered(app::Command::ResetLag)) {
    reset_lag();
    render::post_notice("lag counter reset");
  } else if (b.triggered(app::Command::ResetJs)) {
    const auto& env = game::active_env();
    const bool ok = env && reset_js_height(game::link_actor(), *env.mem);
    render::post_notice(ok ? "jump height reset" : "jump height: Link not found");
  } else if (b.triggered(app::Command::Watches)) {
    show_hud = !show_hud;
    render::post_notice(show_hud ? "watches shown" : "watches hidden");
  }
}

void WatchesFeature::on_frame(bool menu_open) noexcept {
  ensure_init();
  apply_locks();
  measure_motion();
  if (!lag_started_) {
    lag_start_tick_ = platform::monotonic_ticks();
    lag_start_frame_ = game::frame_counter();
    lag_started_ = true;
  }
  if (!menu_open)
    command_input();
  if (built_version_ != version_)
    rebuild_page();
  sync_part();
}

void WatchesFeature::fill_input_display(render::InputDisplayFrame& idf) const noexcept {
  idf.visible = true;
  idf.show_background = input_display_bg;
  idf.show_lstick = input_display_lstick;
  idf.show_rstick = input_display_rstick;
  idf.show_buttons = input_display_buttons;
  idf.style = static_cast<render::InputDisplayStyle>(std::clamp(input_display_style, 0, 2));
  idf.size = static_cast<render::InputDisplaySize>(std::clamp(input_display_size, 0, 2));
  idf.attach = input_display_attach == 1   ? render::InputDisplayAttach::AboveWatches
               : input_display_attach == 2 ? render::InputDisplayAttach::BelowWatches
                                           : render::InputDisplayAttach::Free;
  idf.x = input_display_x;
  idf.y = input_display_y;
  idf.corner = panel_corner(input_display_corner);
  const auto& inp = platform::npad_input();
  const auto st = inp.sticks();
  idf.buttons = inp.held();
  idf.lx = st.lx;
  idf.ly = st.ly;
  idf.rx = st.rx;
  idf.ry = st.ry;
  idf.controller = static_cast<u8>(inp.controller());
}

void WatchesFeature::on_ui_frame(render::UiFrame& ui) noexcept {
  ensure_init();
  const bool menu_open = app::menu_system().is_open();
  // Set each frame by the menu's move: what's moved is shown, and so is the other if it's on, to
  // place one by the other.
  const bool moving_watches = watches_moving, moving_input = input_moving;
  const bool placing = moving_watches || moving_input;
  watches_moving = input_moving = false;

  // The input display, hidden while the menu is open unless it's being placed.
  const bool input_shown = moving_input || (placing && input_display_show);
  if ((input_display_show && !menu_open) || input_shown)
    fill_input_display(ui.input_display);

  const bool shown = moving_watches || (placing && show_hud);
  if ((menu_open && !shown) || (!show_hud && !shown))
    return;
  auto& wf = ui.watches;
  wf.count = 0;
  wf.x = watches_x;
  wf.y = watches_y;
  wf.corner = panel_corner(watches_corner);
  // gz's panel has 26 rows; the header, over the first watch, takes one.
  const usize fit = wf.rows.size() - (app::core_settings().watch_box_header ? 1 : 0);
  for (const WatchEntry& e : store().list) {
    if (e.hidden)
      continue;
    if (wf.count >= fit)
      break;
    auto& row = wf.rows[wf.count++];
    row = render::WatchRow{};
    std::array<char, 48> lbuf{};
    StringSink label(lbuf);
    entry_display_label(e, label);
    copy_to_array(row.label, sv_slice(label.view(), 0, kWatchLabelMax));
    std::array<char, 64> vbuf{};
    StringSink value(vbuf);
    entry_text(e, value);
    copy_to_array(row.value, value.view());
    row.locked = entry_is_locked(e);
  }
  wf.visible = wf.count > 0;
}

// --- the menu: the list -------------------------------------------------------------------------

// The buttons this watch's row has, in order; returns how many.
i32 WatchesFeature::row_parts(const WatchEntry& e, std::span<i32> parts) const noexcept {
  i32 current = 0;
  const bool typed = !entry_types(e, current).empty();
  i32 n = 0;
  parts[n++] = kRemove;
  parts[n++] = kShow;
  if (entry_has_address(e))
    parts[n++] = kWrench;
  if (entry_can_lock(e))
    parts[n++] = kLock;
  parts[n++] = kLabel;
  if (typed)
    parts[n++] = kType;
  parts[n++] = kUp;
  parts[n++] = kDown;
  return n;
}

// The button chosen in a watch's row (a Part).
i32 WatchesFeature::selected_part(usize index) const noexcept {
  if (index >= store().list.size())
    return kRemove;
  std::array<i32, kMaxRowParts> parts{};
  const i32 n = row_parts(store().list[index], parts);
  return parts[static_cast<usize>(std::clamp(part_, 0, n - 1))];
}

void WatchesFeature::watch_row_text(usize index, StringSink& out) noexcept {
  if (index >= store().list.size()) {
    out.push_back('-');
    return;
  }
  const WatchEntry& e = store().list[index];
  std::array<char, 48> lbuf{};
  StringSink label(lbuf);
  entry_label(e, label);
  std::array<char, 64> vbuf{};
  StringSink value(vbuf);
  entry_text(e, value);
  i32 current = 0;
  const auto types = entry_types(e, current);
  std::array<char, kTypeW + 3> type_col{};
  if (!types.empty()) {
    const std::string_view t = sv_slice(types[static_cast<usize>(current)], 0, static_cast<usize>(kTypeW));
    const i32 lpad = (kTypeW - static_cast<i32>(t.size())) / 2;
    const i32 rpad = kTypeW - static_cast<i32>(t.size()) - lpad;
    (void)std::snprintf(type_col.data(), type_col.size(), "<%*s%.*s%*s>", lpad, "",
                        static_cast<int>(t.size()), t.data(), rpad, "");
  } else {
    (void)std::snprintf(type_col.data(), type_col.size(), "%*s", kTypeW + 2, "");
  }
  const char lock = entry_can_lock(e) ? (entry_is_locked(e) ? kIconLock : kIconUnlock) : ' ';
  // the row's cross first, as gz's row icon
  const std::string_view l = label.view(), v = value.view();
  std::array<char, 96> line{};
  const int n = std::snprintf(
      line.data(), line.size(), "%c %c%c %c %c %-*.*s %s %-*.*s %c %c", kIconRemove,
      e.hidden ? kCheckOff : kCheckOn, kWideRest, entry_has_address(e) ? kIconWrench : ' ', lock,
      static_cast<int>(kWatchLabelMax), static_cast<int>(std::min(l.size(), kWatchLabelMax)), l.data(),
      type_col.data(), kRowValueW, static_cast<int>(std::min<usize>(v.size(), kRowValueW)), v.data(),
      kIconUp, kIconDown);
  if (n > 0)
    out.append({line.data(), std::min(static_cast<usize>(n), line.size() - 1)});
}

// Where the chosen button is in the line.
bool WatchesFeature::cursor(i16& start, i16& len) noexcept {
  sync_part();
  const auto* p = app::menu_system().page(page_id_);
  if (!p || p->cursor >= rows_.size())
    return false;
  const usize item = p->cursor;
  switch (rows_[item]) {
    case Row::ArrowUp:
    case Row::ArrowDown:
      start = 0;
      len = 1;
      return true;
    case Row::Tools:
      if (typing_custom()) {
        start = static_cast<i16>(custom_digit_ == kCustomCancel ? 0 : kColToolDigits + custom_digit_);
        len = 1;
      } else if (part_ == kToolKnown) {
        start = 0;
        len = 2;
      } else {
        start = kColToolCustom;
        len = 1;
      }
      return true;
    case Row::Watch:
      break;
    default:
      return false;
  }
  const usize index = row_watch_[item];
  switch (selected_part(index)) {
    case kRemove:
      start = 0, len = 1;
      return true;
    case kShow:
      start = kColShow, len = 2;
      return true;
    case kWrench:
      start = kColWrench, len = 1;
      return true;
    case kLock:
      start = kColLock, len = 1;
      return true;
    case kLabel: {
      std::array<char, 48> lbuf{};
      StringSink label(lbuf);
      if (index < store().list.size())
        entry_label(store().list[index], label);
      start = kColLabel;
      len = static_cast<i16>(std::clamp(static_cast<i32>(label.view().size()), 1, static_cast<i32>(kWatchLabelMax)));
      return true;
    }
    case kUp:
      start = kColUp, len = 1;
      return true;
    case kDown:
      start = kColDown, len = 1;
      return true;
    default: {  // the "< ... >" after the label
      std::array<char, 128> buf{};
      StringSink line(buf);
      watch_row_text(index, line);
      const std::string_view l = line.view();
      usize open = kColLabel + kWatchLabelMax;
      while (open < l.size() && l[open] != '<')
        ++open;
      usize close = open;
      while (close < l.size() && l[close] != '>')
        ++close;
      start = static_cast<i16>(open);
      len = static_cast<i16>(close < l.size() ? close - open + 1 : 0);
      return true;
    }
  }
}

// gz's column: moving between rows of buttons keeps it (cut to the row's last button); onto one
// from any other row, the first.
void WatchesFeature::sync_part() noexcept {
  const auto* p = app::menu_system().page(page_id_);
  if (!p)
    return;
  const usize now = p->cursor;
  if (now == last_cursor_)
    return;
  const auto parts_of = [this](usize item) noexcept -> i32 {
    if (item >= rows_.size())
      return 0;
    if (rows_[item] == Row::Tools)
      return 2;
    if (rows_[item] != Row::Watch || row_watch_[item] >= store().list.size())
      return 0;
    std::array<i32, kMaxRowParts> parts{};
    return row_parts(store().list[row_watch_[item]], parts);
  };
  const bool from_buttons = parts_of(last_cursor_) > 1;
  const i32 n = parts_of(now);
  if (n > 1)
    part_ = from_buttons ? std::min(part_, n - 1) : 0;
  last_cursor_ = now;
  auto* page = app::menu_system().page(page_id_);
  if (page && now < page->items.size() && now < rows_.size() && rows_[now] == Row::Tools)
    page->items[now].hint = kToolHints[static_cast<usize>(std::clamp(part_, 0, 1))];
}

void WatchesFeature::set_part(int dir) noexcept {
  sync_part();
  auto* p = app::menu_system().page(page_id_);
  if (!p || p->cursor >= rows_.size())
    return;
  i32 n = 0;
  if (rows_[p->cursor] == Row::Tools) {
    n = 2;
  } else if (rows_[p->cursor] == Row::Watch && row_watch_[p->cursor] < store().list.size()) {
    std::array<i32, kMaxRowParts> parts{};
    n = row_parts(store().list[row_watch_[p->cursor]], parts);
  }
  if (n < 2)
    return;
  part_ = std::clamp(part_ + (dir < 0 ? -1 : 1), 0, n - 1);
  if (rows_[p->cursor] == Row::Tools)
    p->items[p->cursor].hint = kToolHints[static_cast<usize>(part_)];
}

// Moves the watch at `index` up (-1) or down (1); the window and the cursor follow it.
void WatchesFeature::watch_move_row(usize index, int dir) noexcept {
  const i64 to = static_cast<i64>(index) + dir;
  if (to < 0 || to >= static_cast<i64>(store().list.size()))
    return;
  if (to < watch_top_)
    watch_top_ = static_cast<i32>(to);
  else if (to >= watch_top_ + kWatchRows)
    watch_top_ = static_cast<i32>(to) - kWatchRows + 1;
  select_row_ = static_cast<i32>(to) - watch_top_;  // the row in the window; made an item on rebuild
  move(index, dir);
}

void WatchesFeature::watch_press(usize index) noexcept {
  sync_part();
  if (index >= store().list.size())
    return;
  WatchEntry& e = store().list[index];
  FixedString<48> label_text{};
  {
    auto sink = label_text.sink();
    entry_label(e, sink);
  }
  const char* label = label_text.c_str();
  const i32 button = selected_part(index);
  switch (button) {
    case kRemove:
      render::post_noticef("removed watch %s", label);
      remove(index);
      break;
    case kShow:
      set_hidden(index, !e.hidden);
      render::post_noticef("%s %s", label, e.hidden ? "hidden" : "shown");
      break;
    case kWrench: {
      uptr addr = 0;
      WatchType type = WatchType::F32;
      if (!entry_address(e, addr, type)) {
        render::post_noticef("%s: not in memory right now", label);
        break;
      }
      const u8 size = kMemoryTypeSize[static_cast<usize>(type)];
      const MemViewFormat view = size == 1   ? MemViewFormat::Byte
                                 : size == 2 ? MemViewFormat::Halfword
                                 : size == 8 ? MemViewFormat::Pointer
                                 : type == WatchType::F32 ? MemViewFormat::Float
                                                          : MemViewFormat::Word;
      memview_feature().open_at(addr, view);
      break;
    }
    case kLock:
      if (toggle_lock(index))
        render::post_noticef("%s %s", label, entry_is_locked(e) ? "locked" : "unlocked");
      else
        render::post_noticef("%s: can't lock right now", label);
      break;
    case kLabel:
      app::ui::open_text_input(
          "watch label", e.label.empty() ? label_text.view() : e.label.view(), kWatchLabelMax,
          app::core_settings().system_keyboard, [this, index]() noexcept {
            if (index >= store().list.size())
              return;
            FixedString<48> was{};
            {
              auto b = was.sink();
              entry_label(store().list[index], b);
            }
            const auto text = app::ui::osk().text();
            set_label(index, text);
            if (!text.empty())
              render::post_noticef("renamed %s to %s", was.c_str(), FixedString<64>(text).c_str());
            else
              render::post_noticef("%s: its own name again", was.c_str());
          });
      break;
    case kUp:
    case kDown:
      watch_move_row(index, button == kUp ? -1 : 1);
      break;
    default: {  // the type: the next one
      i32 current = 0;
      if (entry_types(e, current).empty())
        break;
      entry_set_type(index, current + 1);
      const auto types = entry_types(e, current);
      render::post_noticef("%s: %s", label, FixedString<16>(types[static_cast<usize>(current)]).c_str());
      break;
    }
  }
}

// --- the menu: scrolling, the tools row ---------------------------------------------------------

void WatchesFeature::scroll(int dir) noexcept {
  const i32 max_top = std::max(0, static_cast<i32>(store().list.size()) - kWatchRows);
  const i32 top = std::clamp(watch_top_ + dir, 0, max_top);
  if (top != watch_top_) {
    watch_top_ = top;
    built_version_ = ~0u;  // the rows show other watches: rebuilt
  }
}

// gz's arrows: one row at once, then on with menu select's repeat while it is held.
void WatchesFeature::start_scroll(int dir) noexcept {
  scroll(dir);
  if (!app::menu_system().is_open())  // (a remote script's press)
    return;
  app::menu_system().start_edit(
      [this, dir](u32 held, u32, u32) noexcept {
        if (!menu_select_held(held))
          return false;
        if (menu_select_repeated())
          scroll(dir);
        return true;
      },
      dir < 0 ? "L: scroll the list up (held: keeps going)" : "L: scroll the list down (held: keeps going)");
}

bool WatchesFeature::typing_custom() const noexcept {
  auto& ms = app::menu_system();
  const auto* p = ms.page(page_id_);
  return custom_editing_ && ms.editing() && p && ms.current_page() == page_id_ &&
         p->cursor == tools_item_;
}

void WatchesFeature::tools_text(StringSink& out) const noexcept {
  if (typing_custom())
    putf(out, "%c  %c  %0*lx  %.*s", kIconRemove, kIconAdd, kCustomDigits,
         static_cast<unsigned long>(custom_addr_),
         static_cast<int>(kMemoryTypeNames[static_cast<usize>(custom_type_)].size()),
         kMemoryTypeNames[static_cast<usize>(custom_type_)].data());
  else
    putf(out, "%c%c %c", kIconFolder, kWideRest, kIconAdd);
}

// gz's +: a memory watch at an address typed in. It starts from the last memory watch's address
// and type, else main's start as a word.
void WatchesFeature::start_custom_watch() noexcept {
  custom_addr_ = game::active_env().main_base;
  custom_type_ = WatchType::X32;
  for (usize i = store().list.size(); i-- > 0;)
    if (store().list[i].id == kWatchMemory) {
      custom_addr_ = store().list[i].addr;
      custom_type_ = static_cast<WatchType>(store().list[i].type);
      break;
    }
  custom_digit_ = kCustomDigits - 1;
  custom_editing_ = true;
  app::menu_system().start_edit(
      [this](u32, u32, u32) noexcept {
        const bool go_on = custom_watch_edit();
        if (!go_on)
          custom_editing_ = false;
        return go_on;
      },
      kCustomHint);
}

// d-left/right picks a digit (left of the first: the x), d-up/down changes it, L adds the watch
// (on the x: gives it up).
bool WatchesFeature::custom_watch_edit() noexcept {
  if (!custom_editing_)
    return false;
  const u32 fired = menu_dirs_fired();
  const bool was_cancel = custom_digit_ == kCustomCancel;
  if (fired & app::btn::DLeft) {
    custom_digit_ = custom_digit_ > kCustomCancel ? custom_digit_ - 1 : kCustomCancel;
  } else if (fired & app::btn::DRight) {
    custom_digit_ = custom_digit_ < kCustomDigits - 1 ? custom_digit_ + 1 : kCustomDigits - 1;
  } else if (custom_digit_ == kCustomCancel && menu_select_pressed()) {
    render::post_notice("custom watch cancelled");
    return false;
  } else if (custom_digit_ == kCustomCancel) {
    // on the x: nothing to change
  } else if (fired & (app::btn::DUp | app::btn::DDown)) {
    const i32 shift = (kCustomDigits - 1 - custom_digit_) * 4;
    const uptr dir = (fired & app::btn::DUp) ? 1u : 15u;  // the digit goes round, without a carry
    const uptr digit = ((custom_addr_ >> shift & 0xFu) + dir) & 0xFu;
    custom_addr_ = (custom_addr_ & ~(uptr{0xF} << shift)) | digit << shift;
  } else if (menu_select_pressed()) {
    if (add_memory(custom_addr_, custom_type_))
      render::post_noticef("added watch %0*lx", kCustomDigits, static_cast<unsigned long>(custom_addr_));
    else
      render::post_notice("that address is already watched");
    return false;
  }
  if (was_cancel != (custom_digit_ == kCustomCancel))
    app::menu_system().start_edit(
        [this](u32, u32, u32) noexcept {
          const bool go_on = custom_watch_edit();
          if (!go_on)
            custom_editing_ = false;
          return go_on;
        },
        custom_digit_ == kCustomCancel ? kCancelHint : kCustomHint);
  return true;
}

// --- the menu: moving the panels ----------------------------------------------------------------

namespace {

// How far a panel glides this frame: faster the longer the d-pad is held, one for a tap.
i32 glide_step(i32 frames_held) noexcept {
  if (frames_held == 0)
    return 0;
  if (frames_held < 10)
    return 1;
  if (frames_held < 30)
    return 3;
  if (frames_held < 60)
    return 6;
  return 10;
}

}  // namespace

// The watches (or the input display) go to "custom", starting where they were, and the d-pad
// moves them, shown live; L leaves them there.
void WatchesFeature::start_move(bool input) noexcept {
  i32& corner = input ? input_display_corner : watches_corner;
  i32& x = input ? input_display_x : watches_x;
  i32& y = input ? input_display_y : watches_y;
  if (corner != kPlaceCustom) {
    static constexpr std::array<std::array<i16, 2>, kPlaces> kCornerStart = {
        {{0, 0}, {1000, 0}, {0, 1000}, {1000, 1000}, {400, 0}, {400, 1000}, {0, 0}}};
    const usize c = static_cast<usize>(std::clamp(corner, 0, kPlaces - 1));
    x = kCornerStart[c][0];
    y = kCornerStart[c][1];
    corner = kPlaceCustom;
    render::reset_panel_drawn_at(input ? render::MovedPanel::InputDisplay
                                       : render::MovedPanel::Watches);
  }
  (input ? input_moving : watches_moving) = true;
  move_held_ = 0;
  app::menu_system().start_edit(
      [this, input](u32 held, u32, u32) noexcept { return move_panel(input, held); },
      input ? "input display: d-pad moves it   L: done" : "watches: d-pad moves them   L: done", true);
}

bool WatchesFeature::move_panel(bool input, u32 held) noexcept {
  (input ? input_moving : watches_moving) = true;
  i32& x = input ? input_display_x : watches_x;
  i32& y = input ? input_display_y : watches_y;
  // The renderer keeps it whole on screen: follow that only when it really pushed it back (its
  // value is rounded, so taking it every frame would make it creep).
  constexpr i32 kRounding = 3;
  const auto drawn = render::panel_drawn_at(input ? render::MovedPanel::InputDisplay
                                                  : render::MovedPanel::Watches);
  if (drawn.x >= 0 && (drawn.x - x > kRounding || x - drawn.x > kRounding))
    x = drawn.x;
  if (drawn.y >= 0 && (drawn.y - y > kRounding || y - drawn.y > kRounding))
    y = drawn.y;
  if (menu_select_pressed()) {
    move_held_ = 0;
    render::post_notice(input ? "input display moved" : "watches moved");
    return false;
  }
  const auto& b = app::binds();
  const i32 dx = (b.held(app::Command::MenuRight, held) ? 1 : 0) -
                 (b.held(app::Command::MenuLeft, held) ? 1 : 0);
  const i32 dy = (b.held(app::Command::MenuDown, held) ? 1 : 0) -
                 (b.held(app::Command::MenuUp, held) ? 1 : 0);
  move_held_ = dx || dy ? move_held_ + 1 : 0;
  const i32 step = glide_step(move_held_);
  x = std::clamp(x + dx * step, 0, kPosMax);
  y = std::clamp(y + dy * step, 0, kPosMax);
  return true;
}

// --- the menu: the pages ------------------------------------------------------------------------

// The folder: gz's import list, here the built-in watches. Choosing one adds it and goes back.
void WatchesFeature::build_known_page() noexcept {
  auto& ms = app::menu_system();
  const auto id = ms.create_page("known watches");
  if (!id)
    return;
  known_page_id_ = *id;
  app::MenuBuilder b(ms, known_page_id_);
  for (usize w = 0; w < kBuiltinWatchCount; ++w) {
    b.dynamic_value(
         kLabels[w],
         [this, w](StringSink& out) noexcept {
           if (has(static_cast<W>(w)))
             out.cat("(in the list)");
         },
         true,
         [this, w]() noexcept {
           if (!add(static_cast<W>(w))) {
             render::post_notice("that watch is already in the list");
             return;
           }
           render::post_noticef("added watch %s", FixedString<32>(kLabels[w]).c_str());
           app::menu_system().back();
         })
        .activate_on_press()
        .hint("L: add to the list");
  }
  b.back("return");
}

void WatchesFeature::build_page(app::MenuBuilder& m) noexcept {
  const i32 n_watches = static_cast<i32>(store().list.size());
  const auto at = [&]() noexcept { return app::menu_system().page(page_id_)->items.size(); };
  m.check("show on screen", [this]() noexcept { return show_hud; },
          [this](bool on) noexcept { show_hud = on; })
      .check("show in free camera", [this]() noexcept { return freecam_show_watches; },
             [this](bool on) noexcept { freecam_show_watches = on; })
      .hint("keep the watches on screen while the free camera is on")
      .log_label("watches in free camera:")
      .heading("watches box")
      .setting_choice("position", watches_corner, kPlaceNames)
      .action("move watches position", [this]() noexcept { start_move(false); })
      .hint("L: move the watches around the screen")
      .edit_hint("watches: d-pad moves them   L: done", true)
      .heading("watches");
  const bool scrolls = n_watches > kWatchRows;
  if (scrolls) {
    rows_[at()] = Row::ArrowUp;
    m.dynamic_value(
         "",
         [this](StringSink& out) noexcept {
           const i32 n = static_cast<i32>(store().list.size());
           const i32 last = std::min(watch_top_ + kWatchRows, n);
           putf(out, "%c  %d-%d / %d", kIconUp, watch_top_ + 1, last, n);
         },
         true, [this]() noexcept { start_scroll(-1); })
        .activate_on_press()
        .cursor([](i16& start, i16& len) noexcept { return watches_feature().cursor(start, len); })
        .hint("L: scroll the list up (held: keeps going)");
  }
  first_row_ = at();
  for (i32 i = watch_top_; i < n_watches && i < watch_top_ + kWatchRows; ++i) {
    const usize index = static_cast<usize>(i);
    rows_[at()] = Row::Watch;
    row_watch_[at()] = static_cast<u8>(index);
    m.dynamic_value(
         "", [this, index](StringSink& out) noexcept { watch_row_text(index, out); }, true,
         [this, index]() noexcept { watch_press(index); },
         [this](int dir) noexcept { set_part(dir); })
        .activate_on_press()
        .cursor([](i16& start, i16& len) noexcept { return watches_feature().cursor(start, len); })
        .grid()
        .hint(kRowHint);
  }
  m.inner_list(0, 0, 0, 0);
  if (scrolls) {
    // with a scroll bar beside them
    m.inner_list(static_cast<i32>(first_row_), static_cast<i32>(at() - first_row_), n_watches, watch_top_);
    rows_[at()] = Row::ArrowDown;
    m.dynamic_value(
         "", [](StringSink& out) noexcept { out.push_back(kIconDown); }, true,
         [this]() noexcept { start_scroll(1); })
        .activate_on_press()
        .cursor([](i16& start, i16& len) noexcept { return watches_feature().cursor(start, len); })
        .hint("L: scroll the list down (held: keeps going)");
  }
  tools_item_ = at();
  rows_[tools_item_] = Row::Tools;
  m.dynamic_value(
       "", [this](StringSink& out) noexcept { tools_text(out); }, true,
       [this]() noexcept {
         sync_part();
         if (part_ == kToolKnown)
           app::menu_system().goto_page(known_page_id_);
         else
           start_custom_watch();
       },
       [this](int dir) noexcept { set_part(dir); })
      .activate_on_press()
      .cursor([](i16& start, i16& len) noexcept { return watches_feature().cursor(start, len); })
      .grid()
      .hint(kToolHints[0]);
  m.heading("timer")
      .action("start/stop timer", [this]() noexcept { toggle_timer(); })
      .action("reset timer", [this]() noexcept { reset_timer(); })
      .action("reset lag counter", [this]() noexcept { reset_lag(); })
      .back("return");
}

// The watches menu, rebuilt whenever the list changes.
void WatchesFeature::rebuild_page() noexcept {
  built_version_ = version_;
  auto& ms = app::menu_system();
  auto* p = ms.page(page_id_);
  if (!p)
    return;
  const bool on_tools = p->cursor < rows_.size() && rows_[p->cursor] == Row::Tools;
  rows_.fill(Row::Other);
  watch_top_ = std::clamp(watch_top_, 0, std::max(0, static_cast<i32>(store().list.size()) - kWatchRows));
  ms.rebuild_page(page_id_, [this](app::MenuBuilder& m) noexcept { build_page(m); });
  p = ms.page(page_id_);
  if (!p)
    return;
  if (select_row_ >= 0 && first_row_ + static_cast<usize>(select_row_) < p->items.size()) {
    // the cursor goes with a moved row, on the same arrow
    p->cursor = first_row_ + static_cast<usize>(select_row_);
    last_cursor_ = p->cursor;
  } else if (on_tools) {
    p->cursor = tools_item_;
  }
  select_row_ = -1;
  if (p->cursor < rows_.size() && rows_[p->cursor] == Row::Tools)
    p->items[p->cursor].hint = kToolHints[static_cast<usize>(std::clamp(part_, 0, 1))];
}

void WatchesFeature::on_menu(app::MenuBuilder& root) noexcept {
  ensure_init();
  root.submenu("watches", [this](app::MenuBuilder& m) {
    page_id_ = m.page_id();
    built_version_ = ~0u;
  });
  build_known_page();
  rebuild_page();

  root.submenu("settings", [this](app::MenuBuilder& settings) {
    settings.submenu("input display", [this](app::MenuBuilder& sub) {
      sub.heading("display options")
          .setting_toggle("show", input_display_show)
          .hint("the sticks and the buttons held (hidden while the menu is open)")
          .log_label("input display")
          .setting_toggle("background", input_display_bg)
          .indent(2)
          .hint("behind the whole input display, as the watches have")
          .setting_toggle("left stick", input_display_lstick)
          .indent(2)
          .setting_toggle("right stick", input_display_rstick)
          .indent(2)
          .setting_toggle("buttons", input_display_buttons)
          .indent(2)
          .setting_choice("style", input_display_style, kInputStyles)
          .indent(2)
          .hint("row: gz's line   controller: a Pro Controller   minimal: its outlines in one short line")
          .log_label("input display style")
          .setting_choice("size", input_display_size, kInputSizes)
          .indent(2)
          .hint("small, medium, large: half, three quarters or all of the menu's text size")
          .log_label("input display size")
          .setting_choice("attach to watches", input_display_attach, kAttachLabels)
          .indent(2)
          .hint("join it to the watches box, just above or below it at the same width: the two go "
                "where the watches go (while the watches show)")
          .log_label("input display attached")
          .setting_choice("position", input_display_corner, kPlaceNames)
          .indent(2)
          .hint("where it goes on its own (not attached, or with the watches hidden)")
          .log_label("input display position")
          .action("move input display position", [this]() noexcept { start_move(true); })
          .indent(2)
          .hint("L: move the input display around the screen")
          .edit_hint("input display: d-pad moves it   L: done", true)
          .end_group()
          .back("return")
          .indent(1);  // level with show
    });
  });
}

// --- settings.ini (its keys and encoding) --------------------------------------------------------

namespace {

// An int setting, kept only when `ok` accepts it.
template <typename Ok>
void visit_checked(app::SettingsVisitor& v, std::string_view key, i32& value, Ok ok) noexcept {
  i32 read = value;
  v.visit(key, read);
  if (v.is_loading() && ok(read))
    value = read;
}

void visit_flag(app::SettingsVisitor& v, std::string_view key, bool& flag) noexcept {
  i32 n = flag ? 1 : 0;
  v.visit(key, n);
  if (v.is_loading())
    flag = n != 0;
}

// Digits from the start of `p`, advanced past them (0 with none); a number of more than ten digits
// reads as at least 10^10, too big for any field here.
i64 take_number(std::string_view& p) noexcept {
  constexpr i64 kTooBig = 10'000'000'000;
  i64 n = 0;
  while (!p.empty() && p.front() >= '0' && p.front() <= '9') {
    if (n < kTooBig)
      n = n * 10 + (p.front() - '0');
    p.remove_prefix(1);
  }
  return n;
}

}  // namespace

void WatchesFeature::on_settings(app::SettingsVisitor& v) noexcept {
  ensure_init();
  const bool loading = v.is_loading();
  // watch_list=<id>:<display type>:<hidden>,... (memory and actor-bound watches aren't kept), and
  // watch_label_<id>=<name> for each renamed one.
  FixedString<320> list_text{};
  if (!loading) {
    auto sink = list_text.sink();
    bool first = true;
    for (const WatchEntry& e : store().list) {
      if (e.id >= kWatchMemory || actor_bound(e.id))
        continue;
      putf(sink, "%s%d:%d:%d", first ? "" : ",", e.id, store().types[static_cast<usize>(e.id)],
           e.hidden ? 1 : 0);
      first = false;
    }
  }
  constexpr std::string_view kAbsent = "\x01";
  if (loading)
    list_text.assign(kAbsent);
  v.visit_long_string("watch_list", list_text);
  FixedVec<i32, kBuiltinWatchCount> ids{};
  std::array<bool, kBuiltinWatchCount> hidden{};
  bool have_list = false;
  if (loading && list_text.view() != kAbsent) {
    have_list = true;
    std::string_view p = list_text.view();
    while (!p.empty() && p.front() >= '0' && p.front() <= '9' && !ids.full()) {
      const i64 id = take_number(p);
      i64 type = 0, hide = 0;
      if (!p.empty() && p.front() == ':') {
        p.remove_prefix(1);
        type = take_number(p);
      }
      if (!p.empty() && p.front() == ':') {
        p.remove_prefix(1);
        hide = take_number(p);
      }
      if (id < static_cast<i64>(kBuiltinWatchCount)) {
        (void)ids.push_back(static_cast<i32>(id));
        // reduced by its types' count, as the menu steps it (none: left as it is)
        const i64 n = static_cast<i64>(type_names(static_cast<i32>(id)).size());
        if (n > 0)
          store().types[static_cast<usize>(id)] =
              static_cast<u8>((type < 0 || type > kWatchTypeMax ? 0 : type) % n);
        hidden[static_cast<usize>(id)] = hide != 0;
      }
      if (!p.empty() && p.front() == ',')
        p.remove_prefix(1);
    }
  }
  if (loading && !have_list) {
    // watches=<bits>: the format before watch_list, a bit per watch in id order
    i32 bits = -1;
    v.visit("watches", bits);
    if (bits != -1) {
      have_list = true;
      for (usize w = 0; w < kBuiltinWatchCount; ++w)
        if (static_cast<u32>(bits) >> w & 1u)
          (void)ids.push_back(static_cast<i32>(w));
    }
  }
  // labels: read for every id, written for the watches in the list that have one
  std::array<FixedString<64>, kBuiltinWatchCount> labels{};
  for (usize w = 0; w < kBuiltinWatchCount; ++w) {
    FixedString<24> key{};
    key.cat("watch_label_", static_cast<i64>(w));
    if (loading) {
      labels[w].assign(kAbsent);
      v.visit_string(key.view(), labels[w]);
      continue;
    }
    for (const WatchEntry& e : store().list)
      if (e.id == static_cast<i16>(w) && !actor_bound(e.id) && !e.label.empty()) {
        labels[w].assign(e.label.view());
        v.visit_string(key.view(), labels[w]);
      }
  }
  if (loading && have_list) {
    FixedVec<i32, kBuiltinWatchCount> kept{};
    for (const i32 id : ids)
      if (!actor_bound(id))  // (kept by files from before they weren't)
        (void)kept.push_back(id);
    std::array<FixedString<kWatchLabelMax + 1>, kBuiltinWatchCount> old_labels{};
    for (const WatchEntry& e : store().list)
      if (e.id < kWatchMemory)
        old_labels[static_cast<usize>(e.id)] = e.label;
    set_list(kept);
    for (WatchEntry& e : store().list) {
      const usize w = static_cast<usize>(e.id);
      e.label = old_labels[w];
      e.hidden = hidden[w];
    }
  }
  if (loading) {
    for (WatchEntry& e : store().list)
      if (e.id < kWatchMemory && labels[static_cast<usize>(e.id)].view() != kAbsent)
        e.label.assign(sv_slice(labels[static_cast<usize>(e.id)].view(), 0, kWatchLabelMax));
    changed();
  }

  visit_flag(v, "watches_shown", show_hud);
  visit_checked(v, "watch_position", watches_corner, [](i32 c) { return c >= 0 && c < kPlaces; });
  {
    i32 x = watches_x, y = watches_y;
    v.visit("watch_x", x);
    v.visit("watch_y", y);
    if (loading && x >= 0 && x <= kPosMax && y >= 0 && y <= kPosMax)
      watches_x = x, watches_y = y;
  }
  visit_flag(v, "watches_in_free_camera", freecam_show_watches);
  visit_flag(v, "input_display", input_display_show);
  visit_flag(v, "input_display_background", input_display_bg);
  {
    i32 parts = (input_display_lstick ? 1 : 0) | (input_display_rstick ? 2 : 0) |
                (input_display_buttons ? 4 : 0);
    v.visit("input_display_parts", parts);
    if (loading) {
      input_display_lstick = parts & 1;
      input_display_rstick = parts >> 1 & 1;
      input_display_buttons = parts >> 2 & 1;
    }
  }
  {
    i32 style = input_display_style;
    v.visit("input_display_style", style);
    if (loading)
      input_display_style = style >= 0 && style <= 2 ? style : 0;
  }
  visit_checked(v, "input_display_size", input_display_size, [](i32 s) { return s >= 0 && s < 3; });
  visit_checked(v, "input_display_position", input_display_corner,
                [](i32 c) { return c >= 0 && c < kPlaces; });
  visit_checked(v, "input_display_attach", input_display_attach, [](i32 a) { return a >= 0 && a <= 2; });
  {
    i32 x = input_display_x, y = input_display_y;
    v.visit("input_display_x", x);
    v.visit("input_display_y", y);
    if (loading && x >= 0 && x <= kPosMax && y >= 0 && y <= kPosMax)
      input_display_x = x, input_display_y = y;
  }
}

// --- remote (verbs of this tree's own) ----------------------------------------------------------

bool WatchesFeature::remote_watch(std::string_view /*args*/, StringSink& out) noexcept {
  out.cat("map=");
  watch_text(W::Map, out);
  if (const auto pos = game::link_drawn_pos()) {
    out.cat(" pos=(", Fixed{static_cast<f64>(pos->x), 2}, ',');
    out.cat(Fixed{static_cast<f64>(pos->y), 2}, ',', Fixed{static_cast<f64>(pos->z), 2}, ')');
  }
  if (const auto hp = game::link_health())
    out.cat(" hp=", hp->cur.read().value_or(0), '/', hp->max.read().value_or(0));
  return true;
}

bool WatchesFeature::remote_watches(std::string_view args, StringSink& out) noexcept {
  (void)app::remote_toggle_flag("watches", args, show_hud, out);
  return true;
}

bool WatchesFeature::remote_timer(std::string_view args, StringSink& out) noexcept {
  if (!args.empty() && args != "start" && args != "stop" && args != "reset")
    return app::reply_err(out, "timer [start|stop|reset]");
  if (args.empty() || (args == "start" && !timer_running_) || (args == "stop" && timer_running_))
    toggle_timer();
  else if (args == "reset")
    reset_timer();
  out.cat(timer_running_ ? "running" : "stopped");
  return true;
}

std::span<const app::FeatureVerb> WatchesFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{
      app::feature_verb("watch", &WatchesFeature::remote_watch),
      app::feature_verb("watches", &WatchesFeature::remote_watches),
      app::feature_verb("timer", &WatchesFeature::remote_timer)};
  return kVerbs;
}

}  // namespace gz::features
