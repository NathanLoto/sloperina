#include "app/remote.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>

#include "app/binds.hpp"
#include "app/feature.hpp"
#include "app/remote_args.hpp"
#include "app/remote_debug.hpp"
#include "app/remote_menu.hpp"
#include "app/settings.hpp"
#include "core/binary.hpp"
#include "core/hash.hpp"
#include "core/string.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/events.hpp"
#include "game/gamedata.hpp"
#include "game/link.hpp"
#include "game/nav_state.hpp"
#include "game/pause_mgr.hpp"
#include "platform/fs.hpp"
#include "platform/input.hpp"
#include "platform/memory.hpp"
#include "platform/log.hpp"
#include "render/nvn_hook.hpp"

namespace gz::app {

namespace {

constinit RemoteController g_remote{};
// The reply of the script line being run: room for the longest (hitlist's).
constinit FixedString<24576> g_resp{};

constexpr i32 kStickMax = 32767;
constexpr i32 kTalkPress = 2;   // talk: frames A is held
constexpr i32 kTalkGap = 6;     // ... and frames between presses
constexpr i32 kTalkQuiet = 10;  // ... frames with no event and no window before it counts as over
constexpr i32 kFireHoldMax = 60000;
constexpr usize kResultMax = 512;   // a result's "<line> ok|err <text>"
constexpr usize kOutLineMax = 480;  // a line of out.txt, its frame and tag included
// The reply buffer's room less the longest line: a line always fits behind an answer this long.
static_assert(RemoteController::kDirectShortMax ==
              (RemoteController::kOutMax - 1) - (kOutLineMax - 1));
constexpr usize kActorsMax = 24;
constexpr usize kTagHeadMax = 1024;  // the start of a cmd.txt that isn't run, read for its id line

constexpr bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r'; }

constexpr std::string_view skip_spaces(std::string_view s) noexcept {
  usize i = 0;
  while (i < s.size() && is_space(s[i]))
    ++i;
  return sv_slice(s, i);
}

constexpr std::string_view trim_end(std::string_view s) noexcept {
  usize n = s.size();
  while (n > 0 && is_space(s[n - 1]))
    --n;
  return sv_slice(s, 0, n);
}

// The next word of `rest`; `rest` moves past it.
constexpr std::string_view take_word(std::string_view& rest) noexcept {
  rest = skip_spaces(rest);
  usize n = 0;
  while (n < rest.size() && !is_space(rest[n]))
    ++n;
  const std::string_view word = sv_slice(rest, 0, n);
  rest = sv_slice(rest, n < rest.size() ? n + 1 : n);
  return word;
}

// The tag of a script's "id <tag>" line when its first line with something on it is one, else "-".
constexpr std::string_view script_tag(std::string_view text) noexcept {
  while (!text.empty()) {
    const usize nl = text.find('\n');
    std::string_view line = trim_end(skip_spaces(sv_slice(text, 0, nl)));
    text = nl == std::string_view::npos ? std::string_view{} : sv_slice(text, nl + 1);
    if (line.empty() || line.front() == '#')
      continue;
    if (!iequals(take_word(line), "id"))
      return "-";
    line = trim_end(skip_spaces(line));
    return line.empty() ? std::string_view("-") : take_word(line);
  }
  return "-";
}
static_assert(script_tag("\n# a\nid c0ffee\necho\n") == "c0ffee" && script_tag("echo\nid x") == "-");

// Whether a line of `reply` is an error ("err: ..."), which emit_reply makes an err result.
constexpr bool has_error_line(std::string_view reply) noexcept {
  for (usize at = 0; at < reply.size();) {
    if (sv_slice(reply, at).starts_with("err: "))
      return true;
    const usize nl = reply.find('\n', at);
    at = nl == std::string_view::npos ? reply.size() : nl + 1;
  }
  return false;
}
static_assert(has_error_line("| a\nerr: b\n") && !has_error_line("ok: err: \n| err: x"));

// `s` starts with the word `w` (case kept), then a space or the end.
constexpr bool starts_word(std::string_view s, std::string_view w) noexcept {
  return s.starts_with(w) && (s.size() == w.size() || s[w.size()] == ' ' || s[w.size()] == '\t');
}

// A GameData field named in a script: its hash, from "0x..." or the name; nullopt for a bad hash.
std::optional<u32> field_hash(std::string_view name) noexcept {
  if (name.size() >= 2 && name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) {
    u32 hash = 0;
    for (const char c : sv_slice(name, 2)) {
      const int d = c >= '0' && c <= '9'   ? c - '0'
                    : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                           : -1;
      if (d < 0)
        return std::nullopt;
      hash = hash * 16 + static_cast<u32>(d);
    }
    return hash;
  }
  return murmur3(name);
}

}  // namespace

RemoteController& remote_controller() noexcept { return g_remote; }

bool reply_printf(StringSink& out, bool ok, const char* fmt, ...) noexcept {
  std::array<char, kResultMax> buf{};
  std::va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf.data(), buf.size(), fmt, ap);
  va_end(ap);
  if (!ok)
    out.cat("err: ");
  if (n > 0)
    out.append(std::string_view(buf.data(), std::min(static_cast<usize>(n), buf.size() - 1)));
  out.push_back('\n');
  return ok;
}

bool remote_toggle_flag(std::string_view name, std::string_view args, bool& flag,
                        StringSink& out) noexcept {
  const auto next = remote_toggle(args, flag);
  if (!next.has_value()) {
    return reply_err(out, name, " [on|off]");
  }
  const bool changed = *next != flag;
  flag = *next;
  out.cat(name, flag ? "=on\n" : "=off\n");
  return changed;
}

void RemoteController::input_off() noexcept {
  if (arb_)
    arb_->clear_remote();
  input_frames_ = 0;
}

// "input <buttons|-|off> [ls <x> <y>] [rs <x> <y>] [for <frames>]": buttons are names joined with
// '+', a number, or '-' for none; "for 0" lasts until the next input. Returns what's wrong, or null.
const char* RemoteController::run_input(std::string_view args) noexcept {
  std::string_view rest = args;
  const std::string_view buttons = take_word(rest);
  if (iequals(buttons, "off")) {
    input_off();
    return nullptr;
  }
  u32 mask = 0;
  if (iequals(buttons, "-") || iequals(buttons, "none")) {
    mask = 0;
  } else if (const auto number = parse_int(buttons); number.has_value()) {
    mask = static_cast<u32>(*number);
  } else if (const auto bind = parse_bind(buttons); bind.has_value()) {
    mask = bind_to_mask(*bind);
  } else {
    return "buttons: names with + between (A+ZL, at most four), a number (0x41) or -";
  }
  platform::StickOverride sticks{};
  i32 frames = 1;
  for (std::string_view word = take_word(rest); !word.empty(); word = take_word(rest)) {
    const int stick = iequals(word, "ls") ? 0 : iequals(word, "rs") ? 1 : -1;
    if (stick >= 0) {
      std::array<i32, 2> axes{};
      for (i32& axis : axes) {
        const auto v = parse_int(take_word(rest));
        if (!v || *v < -kStickMax || *v > kStickMax)
          return "a stick: ls or rs, then x and y from -32767 to 32767";
        axis = *v;
      }
      (stick == 0 ? sticks.left : sticks.right) = true;
      (stick == 0 ? sticks.values.lx : sticks.values.rx) = axes[0];
      (stick == 0 ? sticks.values.ly : sticks.values.ry) = axes[1];
    } else if (iequals(word, "for")) {
      const auto n = parse_int(take_word(rest));
      if (!n || *n < 0)
        return "for: a number of frames (0: until the next input)";
      frames = *n;
    } else {
      return "after the buttons: ls <x> <y>, rs <x> <y>, for <frames>";
    }
  }
  if (!arb_)
    return "the controller isn't there yet";
  // Only the buttons: the stick direction bits come from the sticks.
  arb_->remote_buttons = mask & 0xFFFFu;
  arb_->remote_sticks = sticks;
  arb_->remote_active = true;
  input_frames_ = static_cast<u32>(frames);
  return nullptr;
}

bool RemoteController::verb_input(std::string_view args, StringSink& out) noexcept {
  if (const char* problem = run_input(args))
    return reply_err(out, "input: ", problem);
  return reply_printf(out, true, "input 0x%x for %d", arb_ ? arb_->remote_buttons : 0u,
                      static_cast<int>(input_frames_));
}

void RemoteController::press(u32 mask) noexcept {
  if (!arb_)
    return;
  arb_->remote_buttons = mask;
  arb_->remote_sticks = {};
  arb_->remote_active = true;
  input_frames_ = kTalkPress;
  talk_.gap = kTalkPress + kTalkGap;
}

// "onerr stop|go": whether a failing line ends the script.
bool RemoteController::verb_onerr(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view how = take_word(rest);
  if (!iequals(how, "stop") && !iequals(how, "go"))
    return reply_err(out, "onerr: stop (end the script at a line that fails) or go");
  stop_on_error_ = iequals(how, "stop");
  out.cat("onerr ", how, '\n');
  return true;
}

// "wait <frames>" or "wait until <condition>".
bool RemoteController::verb_wait(std::string_view args, StringSink& out) noexcept {
  if (args.starts_with("un")) {
    std::string_view rest = args;
    if (!iequals(take_word(rest), "until"))
      return reply_err(out, "wait: a number of frames, or until ...");
    i32 max = remote::kUntilDefaultFrames;
    until_waited_ = 0;
    if (!remote::parse_condition(skip_spaces(rest), until_, max)) {
      until_.kind = remote::Until::None;
      out.cat("err: wait until: ");
      remote::condition_usage(out, "frames (1800 unless said)");
      return false;
    }
    until_left_ = max;
    deferred_ = true;
    return true;
  }
  const auto n = parse_int(args);
  if (!n || *n < 0)
    return reply_err(out, "wait: a number of frames");
  if (held_ && *n > 0)
    return reply_err(out, "wait: the game is held, no frames pass (step lets them through)");
  wait_frames_ = static_cast<u32>(*n);
  out.cat("wait ", *n, '\n');
  return true;
}

bool RemoteController::verb_pause(std::string_view /*args*/, StringSink& out) noexcept {
  if (held_) {
    out.cat("paused\n");
  } else {
    pause_wanted_ = true;
    pause_waiting_ = true;  // its result once the game is held
    deferred_ = true;
  }
  return true;
}

// "step [frames]".
bool RemoteController::verb_step(std::string_view args, StringSink& out) noexcept {
  i32 n = 1;
  if (!args.empty()) {
    const auto v = parse_int(args);
    if (!v || *v < 1)
      return reply_err(out, "step: a number of frames");
    n = *v;
  }
  if (!held_)
    pause_wanted_ = true;
  steps_left_ = n;
  stepping_ = true;  // its result once they've gone through and the game is held again
  deferred_ = true;
  return true;
}

bool RemoteController::verb_run(std::string_view /*args*/, StringSink& out) noexcept {
  // A camera tool's stop is frame advance's too: run lets it go.
  const bool tool_paused = tool_paused_at_ != 0 && game::frame_counter() + 1 - tool_paused_at_ <= 1;
  if (!held_ && !tool_paused) {
    out.cat("running\n");
  } else {
    run_wanted_ = true;
    run_waiting_ = true;
    deferred_ = true;
  }
  return true;
}

// "talk [max <frames>]".
bool RemoteController::verb_talk(std::string_view args, StringSink& out) noexcept {
  i32 frames = remote::kUntilDefaultFrames;
  std::string_view rest = args;
  const std::string_view word = take_word(rest);
  if (!word.empty()) {
    const auto n = iequals(word, "max") ? parse_int(take_word(rest)) : std::nullopt;
    if (!n || *n < 1)
      return reply_err(out, "talk: max <frames> (1800 unless said)");
    frames = *n;
  }
  game::Dialog d;
  (void)game::read_dialog(d);
  talk_ = Talk{};
  talk_.active = true;
  talk_.choose = -1;
  talk_.past_choice = d.state == game::DialogState::Choice;
  talk_.left = frames;
  deferred_ = true;
  return true;
}

// "choose <option>".
bool RemoteController::verb_choose(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const auto n = parse_int(take_word(rest));
  if (!n || *n < 0 || *n > 9)
    return reply_err(out, "choose: the option, 0 for the first");
  game::Dialog d;
  (void)game::read_dialog(d);
  if (d.state != game::DialogState::Choice && d.state != game::DialogState::ChoiceOpening)
    return reply_err(out, "choose: no choice is up (dialog ", game::dialog_state_name(d.state), ")");
  talk_ = Talk{};
  talk_.active = true;
  talk_.choosing = true;
  talk_.choose = *n;
  talk_.left = remote::kUntilDefaultFrames;
  deferred_ = true;
  return true;
}

// "trace <frames>|off".
bool RemoteController::verb_trace(std::string_view args, StringSink& out) noexcept {
  i32 n = 0;
  if (!iequals(args, "off")) {
    const auto v = parse_int(args);
    if (!v || *v < 1)
      return reply_err(out, "trace: a number of frames, or off");
    n = *v;
  }
  trace_left_ = n;
  out.cat("trace ", n, '\n');
  return true;
}

// "fire <command> [frames]": a command by its key in settings.ini (bind_<key>), as if its buttons
// were pressed now, and held for that many frames more.
bool RemoteController::verb_fire(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view key = take_word(rest);
  const std::string_view frames = take_word(rest);
  const CommandMeta* cmd = nullptr;
  for (const CommandMeta& meta : kCommandMeta) {
    if (iequals(meta.bare_key(), key)) {
      cmd = &meta;
      break;
    }
  }
  i32 hold = 0;
  if (!cmd)
    return reply_err(out,
                     "fire: not a command (settings.ini's bind_<key> names: savepos, loadpos, ragdoll...)");
  if (!frames.empty()) {
    const auto n = parse_int(frames);
    if (!n || *n < 0)
      return reply_err(out, "fire: a number of frames to hold it");
    hold = *n;
  }
  const usize i = std::to_underlying(cmd->id);
  if (held_)  // on the next frame let through
    fire_pending_[i] = static_cast<u16>(1 + std::min(hold, kFireHoldMax));
  else
    binds().fire(cmd->id, static_cast<u32>(hold));
  out.cat("fire ", cmd->bare_key(), '\n');
  return true;
}

bool RemoteController::verb_status(std::string_view /*args*/, StringSink& out) noexcept {
  remote::status_text(out, held_);
  return true;
}

void RemoteController::wait_for(const RemoteWait& w) noexcept {
  waiter_ = w;
  deferred_ = true;
}

namespace {

bool verb_echo(std::string_view args, StringSink& out) noexcept {
  out.cat("ok: ", args, '\n');
  return true;
}

// "pausetype [<name or hex id> <+n or -n> | <name> masks <hex> <hex> <hex>]": the game's pause
// types, a type's request count changed, or what it stops.
bool verb_pausetype(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view name = take_word(rest);
  const std::string_view by = take_word(rest);
  if (!name.empty() && iequals(by, "masks")) {
    std::array<u32, 3> masks{};
    for (u32& m : masks)
      m = game::pause_id(take_word(rest));
    std::array<u32, 3> was{};
    if (!game::pause_set_masks(game::pause_id(name), masks, &was))
      return reply_err(out, "pausetype: no such type");
    return reply_printf(out, true, "pausetype %.*s masks %08x %08x %08x (were %08x %08x %08x)",
                        pf_len(name), name.data(), masks[0], masks[1], masks[2], was[0], was[1],
                        was[2]);
  }
  if (!name.empty()) {
    const u32 id = game::pause_id(name);
    const auto delta = by.empty() ? std::nullopt : parse_int(by[0] == '+' ? sv_slice(by, 1) : by);
    if (!delta || !game::pause_add(id, *delta))
      return reply_err(out,
                       "pausetype: a type's name or hex id, then +n or -n (and the manager found)");
    return reply_printf(out, true, "pausetype %.*s %#x: count %d", pf_len(name), name.data(), id,
                        static_cast<int>(game::pause_count(id).value_or(-1)));
  }
  FixedString<2048> list;
  auto ls = list.sink();
  game::pause_list(ls);
  std::string_view text = list.view();
  while (!text.empty()) {
    const usize nl = text.find('\n');
    std::string_view row = sv_slice(text, 0, nl);
    text = nl == std::string_view::npos ? std::string_view{} : sv_slice(text, nl + 1);
    // The type's name as the game has it, then its id and masks in lower-case hex.
    const usize name_end = row.find(" 0x");
    out.cat("pausetype: ", sv_slice(row, 0, name_end));
    if (name_end != std::string_view::npos)
      for (const char c : sv_slice(row, name_end))
        out.push_back(ascii_lower(c));
    out.push_back('\n');
  }
  return true;
}

// "texdump <hex texture> [bytes a pixel]": that texture's rows, written by the renderer. The bytes
// a pixel are used only for a format the renderer doesn't know.
bool verb_texdump(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const u64 texture = parse_hex_prefix(take_word(rest));
  i32 bpp = 8;
  if (const auto b = take_word(rest); !b.empty())
    bpp = parse_int(b).value_or(bpp);
  render::nvn_request_texdump(static_cast<uptr>(texture), bpp);
  return reply_printf(out, texture != 0, "texdump %#llx", static_cast<unsigned long long>(texture));
}

// "dumpmain [hex size]": main's readable regions from its base up to base + size (default 0x6000000)
// written to sloperinaGZ/main-dump.bin at their offsets from the base, gaps left as zeros, for
// disassembly (exefs main is compressed). The game waits while it's written.
bool verb_dumpmain(std::string_view args, StringSink& out) noexcept {
  const auto& env = game::active_env();
  if (!env)
    return reply_err(out, "dumpmain: the game isn't known");
  std::string_view rest = args;
  u64 size = parse_hex_prefix(take_word(rest));
  if (size == 0)
    size = 0x6000000u;
  auto& fs = platform::sd_fs();
  constexpr auto kPath = platform::sd_path<"main-dump.bin">();
  (void)fs.delete_file(kPath);
  auto file = fs.create_file(kPath, 0).has_value()
                  ? fs.open_scoped_file(kPath, platform::OpenMode::Write | platform::OpenMode::AllowAppend)
                  : Err(platform::FsError::IoError);
  if (!file.has_value())
    return reply_err(out, "dumpmain: can't make ", kPath);
  const uptr base = env.main_base;
  u64 written = 0;
  u32 regions = 0;
  bool failed = false;
  platform::for_each_region(base, base + static_cast<uptr>(size), platform::MemPerm::Read,
                            [&](const platform::Region& r) noexcept {
                              const uptr from = std::max(r.base, base);
                              const uptr to = std::min(r.end(), base + static_cast<uptr>(size));
                              if (to <= from)
                                return true;
                              if (!file->write_at(static_cast<i64>(from - base), platform::span_at(from, to - from))
                                       .has_value()) {
                                failed = true;
                                return false;
                              }
                              written += to - from;
                              ++regions;
                              return true;
                            });
  platform::log_printf("dumpmain: %u regions, %llu bytes from %#lx%s", regions,
                       static_cast<unsigned long long>(written), static_cast<unsigned long>(base),
                       failed ? " (a write failed)" : "");
  return reply_printf(out, !failed, "dumpmain %u regions %llu bytes base %#lx", regions,
                      static_cast<unsigned long long>(written), static_cast<unsigned long>(base));
}

// "event <name> [here | actor <name> | at <x> <y> <z> [facing]]": the event started by its name
// (an RSDB EventSetting row), with a starter whose place the event puts its StarterPos actors at.
bool verb_event(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view name = take_word(rest);
  if (name.empty())
    return reply_err(out, "event: an event's name");
  const std::string_view where = take_word(rest);
  const bool with_starter = !where.empty();
  std::array<f64, 4> sp{};
  uptr actor = 0;
  std::array<char, 64> what{};
  if (iequals(where, "here")) {
    actor = game::link_actor();
    const auto me = game::link_drawn_pos();
    if (!me)
      return reply_err(out, "event: Link not found");
    sp = {me->x, me->y, me->z, game::read_link_state().facing};
    std::snprintf(what.data(), what.size(), "Link");
  } else if (iequals(where, "actor")) {
    const std::string_view who = take_word(rest);
    if (who.empty())
      return reply_err(out, "event: actor <name>");
    game::ActorNear a{};
    if (!remote::nearest_named(who, remote::kNearRadius, &a))
      return reply_printf(out, false, "event: no %.*s within %.0f m", pf_len(who), who.data(),
                          static_cast<double>(remote::kNearRadius));
    actor = a.ptr;
    sp = {a.pos.x, a.pos.y, a.pos.z, 0};
    std::snprintf(what.data(), what.size(), "%.*s", pf_len(who), who.data());
  } else if (iequals(where, "at")) {
    int n = 0;
    for (std::string_view w = take_word(rest); !w.empty() && n < 5; w = take_word(rest), ++n) {
      const auto v = n >= 4 ? std::nullopt : parse_decimal(w);
      if (!v)
        n = 9;
      else
        sp[static_cast<usize>(n)] = *v;
    }
    if (n < 3 || n > 4)
      return reply_err(out, "event: at <x> <y> <z> [facing]");
    std::snprintf(what.data(), what.size(), "at %.2f %.2f %.2f", sp[0], sp[1], sp[2]);
  } else if (with_starter) {
    return reply_err(out, "event: <name> [here | actor <name> | at <x> <y> <z> [facing]]");
  }
  const auto& env = game::active_env();
  if (!env)
    return reply_err(out, with_starter ? "event: a starter isn't known for this game version"
                                       : "event: not known for this game version");
  if (!env.follow_main(env.build->event_mgr_ptr, {0, 0}).has_value())
    return reply_err(out, "event: no event manager");
  bool ok = false;
  if (with_starter) {
    const f32 rad = static_cast<f32>(sp[3] * 3.14159265 / 180);
    const f32 c = std::cos(rad), sn = std::sin(rad);
    Mat34 m;
    m.m[0][0] = c, m.m[0][1] = 0, m.m[0][2] = sn, m.m[0][3] = static_cast<f32>(sp[0]);
    m.m[1][0] = 0, m.m[1][1] = 1, m.m[1][2] = 0, m.m[1][3] = static_cast<f32>(sp[1]);
    m.m[2][0] = -sn, m.m[2][1] = 0, m.m[2][2] = c, m.m[2][3] = static_cast<f32>(sp[2]);
    ok = game::request_event_from(name, m, actor);
    return reply_printf(out, ok, "event %.*s, starter %s (%.2f %.2f %.2f facing %.1f): %s",
                        pf_len(name), name.data(), what.data(), sp[0], sp[1], sp[2], sp[3],
                        ok ? "accepted" : "refused");
  }
  ok = game::request_event(name);
  return reply_printf(out, ok, "event %.*s: %s", pf_len(name), name.data(),
                      ok ? "accepted" : "refused");
}

// "flag <name or 0xhash> [value]": a saved Bool (else Int) field, read or set.
bool verb_flag(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view name = take_word(rest);
  rest = skip_spaces(rest);
  if (name.empty())
    return reply_err(out, "flag: a field name or 0x hash, then optionally a value");
  const auto gd = game::active_gamedata();
  if (!gd.has_value() || !gd->ready())
    return reply_err(out, "flag: the game's fields aren't ready");
  const auto hash = field_hash(name);
  if (!hash)
    return reply_err(out, "flag: ", name, " is not a hash");
  auto b = gd->get_bool(*hash);
  auto i = b.has_value() ? std::nullopt : gd->get_int(*hash);
  if (!b && !i)
    return reply_printf(out, false, "flag: no Bool or Int field %.*s (0x%08x)", pf_len(name),
                        name.data(), *hash);
  if (!rest.empty()) {
    const auto value = parse_int(rest);
    if (!value)
      return reply_err(out, "flag: the value is a number");
    if (b) {
      (void)gd->set_bool(*hash, *value != 0);
      b = gd->get_bool(*hash).value_or(*b);
    } else {
      (void)gd->poke_int(*hash, *value);
      i = gd->get_int(*hash).value_or(*i);
    }
  }
  if (b)
    return reply_printf(out, true, "%.*s 0x%08x bool %d", pf_len(name), name.data(), *hash,
                        *b ? 1 : 0);
  return reply_printf(out, true, "%.*s 0x%08x int %d", pf_len(name), name.data(), *hash,
                      static_cast<int>(*i));
}

// "str <name or 0xhash> [value]": a String field, read or set ("-" for empty).
bool verb_str(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view name = take_word(rest);
  const std::string_view value = trim_end(skip_spaces(rest));
  if (name.empty())
    return reply_err(out, "str: a field name or 0x hash, then optionally a value (- for empty)");
  const auto gd = game::active_gamedata();
  if (!gd.has_value() || !gd->ready())
    return reply_err(out, "str: the game's fields aren't ready");
  std::optional<u32> hash = murmur3(name);
  if (name.size() >= 2 && name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) {
    const auto h = parse_int(name);
    if (!h)
      return reply_err(out, "str: ", name, " is not a hash");
    hash = static_cast<u32>(*h);
  }
  if (!value.empty() && !gd->set_str(*hash, iequals(value, "-") ? std::string_view{} : value))
    return reply_printf(out, false, "str: can't set %.*s (0x%08x)", pf_len(name), name.data(),
                        *hash);
  const auto now = gd->get_str(*hash);
  if (!now)
    return reply_printf(out, false, "str: no String field %.*s (0x%08x)", pf_len(name),
                        name.data(), *hash);
  return reply_printf(out, true, "%.*s 0x%08x = \"%s\"", pf_len(name), name.data(), *hash,
                      now->c_str());
}

// "actors [metres]": the actors within that many metres of Link (6 unless said), nearest first.
bool verb_actors(std::string_view args, StringSink& out) noexcept {
  i32 radius = 6;
  if (!args.empty()) {
    const auto r = parse_int(args);
    if (!r || *r < 1)
      return reply_err(out, "actors: a distance in metres");
    radius = *r;
  }
  static constinit std::array<game::ActorNear, kActorsMax> near{};
  const usize n = game::actors_near(static_cast<f32>(radius), near);
  for (usize i = 0; i < n; ++i) {
    const auto& a = near[i];
    reply_printf(out, true, "| %.2f %.80s %.2f %.2f %.2f %#lx", static_cast<double>(a.distance),
                 a.name.c_str(), static_cast<double>(a.pos.x), static_cast<double>(a.pos.y),
                 static_cast<double>(a.pos.z), static_cast<unsigned long>(a.ptr));
  }
  return reply_printf(out, true, "%d actors within %d m", static_cast<int>(n), radius);
}

constexpr std::array<RemoteVerb, 8> kVerbs{{
    {"echo", verb_echo},
    {"pausetype", verb_pausetype},
    {"texdump", verb_texdump},
    {"dumpmain", verb_dumpmain},
    {"event", verb_event},
    {"flag", verb_flag},
    {"str", verb_str},
    {"actors", verb_actors},
}};

}  // namespace

bool RemoteController::dispatch_line(std::string_view raw, StringSink& out) noexcept {
  std::string_view args = trim_end(skip_spaces(raw));
  if (args.empty() || args.front() == '#')
    return true;
  const std::string_view cmd = take_word(args);
  args = trim_end(skip_spaces(args));

  using ControllerVerb = bool (RemoteController::*)(std::string_view, StringSink&) noexcept;
  struct MemberVerb {
    std::string_view name;
    ControllerVerb run;
  };
  static constexpr std::array<MemberVerb, 11> kControllerVerbs{{
      {"onerr", &RemoteController::verb_onerr},
      {"status", &RemoteController::verb_status},
      {"wait", &RemoteController::verb_wait},
      {"pause", &RemoteController::verb_pause},
      {"step", &RemoteController::verb_step},
      {"run", &RemoteController::verb_run},
      {"talk", &RemoteController::verb_talk},
      {"choose", &RemoteController::verb_choose},
      {"trace", &RemoteController::verb_trace},
      {"input", &RemoteController::verb_input},
      {"fire", &RemoteController::verb_fire},
  }};

  if (const MemberVerb* v = find_verb(std::span<const MemberVerb>(kControllerVerbs), cmd))
    return (this->*v->run)(args, out);
  for (const auto verbs : {std::span<const RemoteVerb>(kVerbs), remote::menu_verbs(),
                           remote::debug_verbs()}) {
    if (auto ok = run_verb(verbs, cmd, args, out); ok.has_value())
      return *ok;
  }
  for (Feature* f : feature_registry()) {
    if (!f)
      continue;
    if (const FeatureVerb* v = find_verb(f->remote_verbs(), cmd)) {
      const usize from = out.size();
      const bool ok = (f->*v->run)(args, out);
      // a reply with an error line in it failed, as its result lines say
      return ok && !has_error_line(sv_slice(out.view(), from));
    }
  }
  return reply_err(out, "not a command: ", cmd);
}

bool RemoteController::run_control_line(std::string_view verb, std::string_view args,
                                        StringSink& out, bool& ok) noexcept {
  ok = true;
  if (iequals(verb, "repeat") && starts_word(args, "until")) {
    std::string_view rest = args;
    (void)take_word(rest);
    i32 max = remote::kUntilDefaultRounds;
    if (repeat_depth_ >= kRepeatDepth) {
      ok = reply_err(out, "repeat: more than ", kRepeatDepth, " inside one another");
      return true;
    }
    if (!remote::parse_condition(rest, repeat_conds_[repeat_depth_], max)) {
      out.cat("err: repeat until: ");
      remote::condition_usage(out, "rounds (100 unless said)");
      ok = false;
      return true;
    }
    repeats_[repeat_depth_++] = RepeatFrame{cursor_, line_no_, max, 0, true};
    return true;
  }
  if (iequals(verb, "repeat")) {
    const auto n = parse_int(args);
    if (!n || *n < 1) {
      ok = reply_err(out, "repeat: how many times");
      return true;
    }
    if (repeat_depth_ >= kRepeatDepth) {
      ok = reply_err(out, "repeat: more than ", kRepeatDepth, " inside one another");
      return true;
    }
    repeats_[repeat_depth_++] = RepeatFrame{cursor_, line_no_, *n, 0, false};
    return true;
  }
  if (iequals(verb, "end")) {
    if (repeat_depth_ == 0) {
      ok = reply_err(out, "end: no repeat to end");
      return true;
    }
    RepeatFrame& top = repeats_[repeat_depth_ - 1];
    if (top.until) {
      ++top.rounds;
      if (remote::condition_met(repeat_conds_[repeat_depth_ - 1])) {
        out.cat("until met after ", top.rounds, " rounds\n");
        --repeat_depth_;
      } else if (top.rounds >= top.left) {
        ok = reply_err(out, "until: not met after ", top.rounds, " rounds");
        --repeat_depth_;
      } else {
        cursor_ = top.cursor;
        line_no_ = top.line_no;
      }
    } else if (--top.left > 0) {
      cursor_ = top.cursor;
      line_no_ = top.line_no;
    } else {
      --repeat_depth_;
    }
    return true;
  }
  return false;
}

void RemoteController::out_line(std::string_view text) noexcept {
  std::array<char, kOutLineMax> line{};
  int n = 0;
  if (direct_)
    n = std::snprintf(line.data(), line.size(), "%.*s\n", pf_len(text), text.data());
  else
    n = std::snprintf(line.data(), line.size(), "%u %s %.*s\n",
                      static_cast<unsigned>(game::frame_counter()), tag_.c_str(), pf_len(text),
                      text.data());
  if (n < 0)
    return;
  if (static_cast<usize>(n) >= line.size()) {
    n = static_cast<int>(line.size()) - 1;
    line[static_cast<usize>(n) - 1] = '\n';
  }
  if (fs_ && out_.size() + static_cast<usize>(n) > out_.capacity())
    flush(*fs_);
  out_.append(std::string_view(line.data(), static_cast<usize>(n)));
}

void RemoteController::result(bool ok, std::string_view text) noexcept {
  std::array<char, kResultMax> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%u %s %.*s", line_no_, ok ? "ok" : "err",
                              pf_len(text), text.data());
  const std::string_view line =
      trim_end(std::string_view(buf.data(), n < 0 ? 0 : std::min(static_cast<usize>(n), buf.size() - 1)));
  out_line(line);
  platform::log_printf("remote: %s %.*s", tag_.c_str(), pf_len(line), line.data());
  if (!ok && stop_on_error_ && running_)
    stop_now_ = true;
}

void RemoteController::emit_reply(bool ok, std::string_view reply) noexcept {
  // The last line that is a plain result takes the verb's own ok.
  usize last_plain = std::string_view::npos;
  for (usize at = 0; at < reply.size();) {
    const usize nl = reply.find('\n', at);
    const std::string_view line = sv_slice(reply, at, nl == std::string_view::npos ? nl : nl - at);
    if (!line.starts_with("| ") && !line.starts_with("err: ") && !line.starts_with("ok: "))
      last_plain = at;
    at = nl == std::string_view::npos ? reply.size() : nl + 1;
  }
  bool any = false;
  for (usize at = 0; at < reply.size();) {
    const usize nl = reply.find('\n', at);
    const std::string_view line = sv_slice(reply, at, nl == std::string_view::npos ? nl : nl - at);
    if (line.starts_with("| ")) {
      std::array<char, kResultMax> buf{};
      const int n = std::snprintf(buf.data(), buf.size(), "%u %.*s", line_no_, pf_len(line),
                                  line.data());
      if (n > 0)
        out_line(std::string_view(buf.data(), std::min(static_cast<usize>(n), buf.size() - 1)));
    } else if (line.starts_with("err: ")) {
      result(false, sv_slice(line, 5));
      any = true;
    } else if (line.starts_with("ok: ")) {
      result(true, sv_slice(line, 4));
      any = true;
    } else {
      result(at == last_plain ? ok : true, line);
      any = true;
    }
    at = nl == std::string_view::npos ? reply.size() : nl + 1;
  }
  if (!any)
    result(ok, {});
}

void RemoteController::trace_line() noexcept {
  FixedString<256> text;
  auto sink = text.sink();
  remote::trace_text(sink);
  std::array<char, kResultMax> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%u %.*s", line_no_,
                              pf_len(trim_ascii(text.view())), trim_ascii(text.view()).data());
  if (n > 0)
    out_line(std::string_view(buf.data(), std::min(static_cast<usize>(n), buf.size() - 1)));
}

void RemoteController::choose_frame(i32 state, i32 cursor) noexcept {
  ++talk_.frames;
  if (talk_.gap > 0) {
    --talk_.gap;
    return;
  }
  const auto s = static_cast<game::DialogState>(state);
  if (s == game::DialogState::ChoiceOpening)
    return;
  FixedString<96> text;
  if (s != game::DialogState::Choice) {  // taken
    talk_.active = false;
    text.cat("choose: took option ", talk_.choose, " after ", talk_.frames, " frames");
    result(true, text.view());
    return;
  }
  if (--talk_.left <= 0) {
    talk_.active = false;
    text.cat("choose: the cursor stayed at ", cursor);
    result(false, text.view());
    return;
  }
  if (talk_.messages)  // A pressed: wait for the window to leave the choice
    return;
  if (cursor < talk_.choose) {
    press(btn::DDown);
  } else if (cursor > talk_.choose) {
    press(btn::DUp);
  } else {
    press(btn::A);
    talk_.messages = 1;
  }
}

void RemoteController::talk_frame() noexcept {
  game::Dialog d;
  (void)game::read_dialog(d);
  if (talk_.choosing) {
    choose_frame(static_cast<i32>(d.state), d.cursor);
    return;
  }
  ++talk_.frames;
  if (talk_.past_choice && d.state != game::DialogState::Choice)
    talk_.past_choice = false;
  if (d.open() && !d.msg.empty() && d.msg.view() != talk_.msg.view()) {
    talk_.msg.assign(d.msg.view());
    ++talk_.messages;
  }
  const std::string_view last = talk_.msg.empty() ? std::string_view("-") : talk_.msg.view();
  FixedString<256> text;
  if (d.state == game::DialogState::Choice && !talk_.past_choice) {
    talk_.active = false;
    text.cat("talk: choice at ", d.msg.view(), ", cursor ", d.cursor, ", after ", talk_.frames);
    text.cat(" frames and ", talk_.messages, " messages");
    result(true, text.view());
    return;
  }
  const bool event = game::event_running();
  talk_.quiet = d.open() || event ? 0 : talk_.quiet + 1;
  if (talk_.quiet >= kTalkQuiet) {
    talk_.active = false;
    text.cat("talk: over after ", talk_.frames, " frames, ", talk_.messages, " messages, last ");
    text.cat(last);
    result(true, text.view());
    return;
  }
  if (--talk_.left <= 0) {
    talk_.active = false;
    text.cat("talk: still going after ", talk_.frames, " frames (dialog ");
    text.cat(game::dialog_state_name(d.state));
    text.cat(event ? ", event running), last " : ", event none), last ", last);
    result(false, text.view());
    return;
  }
  // A while the text types or waits; the page turning and the choices appearing need nothing.
  if (talk_.gap > 0)
    --talk_.gap;
  else if (d.state == game::DialogState::Typing || d.state == game::DialogState::Waiting)
    press(btn::A);
}

bool RemoteController::waiting(bool held) noexcept {
  FixedString<128> text;
  if (wait_frames_ > 0) {
    if (!held || stepping_)
      return true;
    // The game was held while it waited (frame advance, or leaving a camera tool under it): no
    // frames pass now, so it ends here rather than never.
    text.cat("wait: the game was held with ", wait_frames_);
    text.cat(" frames to go (step lets them through)");
    wait_frames_ = 0;
    result(false, text.view());
    text.clear();
  }
  if (waiter_.step) {
    FixedString<512> said;
    auto sink = said.sink();
    bool ok = true;
    if (waiter_.step(false, sink, ok)) {
      waiter_ = {};
      emit_reply(ok, said.view());
    }
  }
  const bool placing = waiter_.step && !waiter_.held_name.empty();
  const bool until = until_.kind != remote::Until::None;
  if ((talk_.active || placing || until) && held && !stepping_ && script_held_) {
    // Held by this script's own pause: nothing would let the game go. A hold from frame
    // advance's buttons only pauses the wait.
    text.append(talk_.active ? (talk_.choosing ? "choose" : "talk")
                : placing    ? waiter_.held_name
                             : "until");
    text.cat(": the script holds the game (step or run lets it go)");
    talk_.active = false;
    if (placing)
      waiter_ = {};
    until_.kind = remote::Until::None;
    result(false, text.view());
    text.clear();
  }
  if (talk_.active || waiter_.step)
    return true;
  if (until_.kind != remote::Until::None) {
    const bool met = remote::condition_met(until_);
    if (!met && until_left_ > 0)
      return true;
    until_.kind = remote::Until::None;
    text.cat(met ? "until met after " : "until: not met after ", until_waited_, " frames");
    result(met, text.view());
  }
  if (pause_waiting_) {
    if (!held)
      return true;
    pause_waiting_ = false;
    script_held_ = true;
    result(true, "paused");
  }
  if (stepping_) {
    if (steps_left_ > 0 || !held)
      return true;
    stepping_ = false;
    script_held_ = true;
    result(true, "stepped");
  }
  if (run_waiting_) {
    if (held)
      return true;
    run_waiting_ = false;
    result(true, "running");
  }
  return false;
}

void RemoteController::start_script(usize len) noexcept {
  script_len_ = static_cast<u32>(len);
  cursor_ = 0;
  repeat_depth_ = 0;
  stop_on_error_ = false;
  running_ = true;
}

// Takes remote_cmd.txt if there is one (the direct protocol). An empty one is left alone: its sender
// may not have written it yet. One too long to run, that can't be read or that can't be deleted isn't
// run, and is answered with why. One that can't be deleted is answered once, not again while it stays;
// each look tries the delete again, and once it works the file is taken as any other. Returns whether
// it took a file, run or answered.
bool RemoteController::load_direct(platform::IFileSystem& fs) noexcept {
  auto n = fs.read_file(kRemoteCmdPath, bytes_of(script_.data(), script_.size() - 1));
  if (!n.has_value() && n.error() == platform::FsError::NotFound) {
    direct_stuck_ = false;
    return false;
  }
  if (n.has_value() && *n == 0)
    return false;
  const bool deleted = fs.delete_file(kRemoteCmdPath).has_value();
  if (!deleted && direct_stuck_)
    return false;
  direct_stuck_ = !deleted;
  // What the last script left (a trace's lines): a cmd.txt script's goes on to out.txt. A direct
  // script's is dropped: whatever is written next starts a new remote_out.txt.
  if (direct_)
    out_.clear();
  else
    flush(fs);
  if (!deleted || !n.has_value()) {
    FixedString<64> text;
    if (!deleted)
      text.cat("remote_cmd.txt can't be deleted: not run");
    else if (n.error() == platform::FsError::BufferTooSmall)
      text.cat("remote_cmd.txt is over ", kScriptMax - 1, " bytes: not run");
    else
      text.cat("remote_cmd.txt can't be read: not run");
    refuse_direct(fs, text.view());
    return true;
  }
  direct_ = true;
  direct_written_ = false;
  direct_open_ = true;
  direct_ended_ = false;
  line_no_ = 0;
  tag_.assign("-");
  start_script(*n);
  return true;
}

// Written to remote_out.txt at once, not through out_: what a cmd.txt script has written or still
// writes (a trace's lines) goes on to out.txt, under its own line number and tag. Lines of a direct
// script's trace that come later are added behind it and a line "end".
void RemoteController::refuse_direct(platform::IFileSystem& fs, std::string_view text) noexcept {
  FixedString<96> line;
  line.cat("0 err ", text);
  platform::log_printf("remote: - %.*s", pf_len(line.view()), line.view().data());
  line.cat('\n');
  (void)fs.create_dir(kSettingsDir);
  (void)fs.write_file(kRemoteOutPath, bytes_of(line.view().data(), line.size()));
  direct_written_ = true;
  direct_open_ = false;
  direct_ended_ = false;
}

// Takes cmd.txt if there is one: read it, delete it (so the next can be written), start it.
bool RemoteController::poll(platform::IFileSystem& fs) noexcept {
  if (++poll_calls_ < kPollCalls)
    return false;
  poll_calls_ = 0;
  auto file = fs.open_file(kToolCmdPath, platform::OpenMode::Read);
  if (!file.has_value()) {
    stuck_ = false;
    if (++polls_ < kDirectPollEvery)
      return false;
    polls_ = 0;
    return load_direct(fs);
  }
  const i64 size = fs.file_size(*file).value_or(-1);
  const bool fits = size >= 0 && static_cast<u64>(size) < kScriptMax;
  usize got = 0;
  bool read = true;
  if (fits && size > 0) {
    const auto n = fs.read_at(*file, 0, bytes_of(script_.data(), static_cast<usize>(size)));
    read = n.has_value();
    got = n.value_or(0);
  }
  // The tag a script that can't run is answered under: if the whole can't be read, from the whole
  // lines of its first kTagHeadMax bytes (read into script_, as it won't be run).
  FixedString<24> tag;
  if (fits && read) {
    tag.assign(script_tag(std::string_view(script_.data(), got)));
  } else {
    const usize n = fs.read_at(*file, 0, bytes_of(script_.data(), kTagHeadMax)).value_or(0);
    std::string_view head(script_.data(), n);
    if (n == kTagHeadMax) {  // the line cut at its end left out, a first line that long too
      const usize nl = head.rfind('\n');
      head = nl == std::string_view::npos ? std::string_view{} : sv_slice(head, 0, nl);
    }
    tag.assign(script_tag(head));
  }
  fs.close_file(*file);
  if (stuck_)
    return false;
  flush(fs);  // what the last script left (a trace's lines) goes where that script's answer went
  direct_ = false;
  line_no_ = 0;
  tag_.assign("-");
  if (!fs.delete_file(kToolCmdPath).has_value()) {
    stuck_ = true;
    refuse(tag.view(), "cmd.txt can't be deleted: not run");
    return true;
  }
  if (!fits) {
    FixedString<64> text;
    text.cat("cmd.txt is over ", kScriptMax - 1, " bytes: not run");
    refuse(tag.view(), text.view());
    return true;
  }
  if (!read) {
    refuse(tag.view(), "cmd.txt can't be read: not run");
    return true;
  }
  start_script(got);
  return true;
}

void RemoteController::refuse(std::string_view tag, std::string_view text) noexcept {
  tag_.assign(tag);
  result(false, text);
  out_line("end");
}

std::optional<std::string_view> RemoteController::next_line() noexcept {
  const std::string_view script(script_.data(), script_len_);
  while (cursor_ < script.size()) {
    const usize nl = script.find('\n', cursor_);
    const usize end = nl == std::string_view::npos ? script.size() : nl;
    // A copy's worth: the rest of a long line is left out.
    const usize len = std::min<usize>(end - cursor_, kLineMax - 1);
    const std::string_view line = trim_end(skip_spaces(sv_slice(script, cursor_, len)));
    cursor_ = static_cast<u32>(end < script.size() ? end + 1 : end);
    ++line_no_;
    if (!line.empty() && line.front() != '#')
      return line;
  }
  return std::nullopt;
}

void RemoteController::run_line(std::string_view line) noexcept {
  std::string_view args = line;
  const std::string_view verb = take_word(args);
  args = trim_end(skip_spaces(args));
  if (iequals(verb, "id")) {
    std::string_view rest = args;
    tag_.assign(args.empty() ? std::string_view("-") : take_word(rest));
    return;
  }
  auto& resp = g_resp;
  resp.clear();
  auto sink = resp.sink();
  bool ok = true;
  deferred_ = false;
  if (run_control_line(verb, args, sink, ok)) {
    if (ok && resp.empty())  // repeat / end say nothing unless something went wrong or ended
      return;
  } else {
    ok = dispatch_line(line, sink);
  }
  if (deferred_ && ok)
    return;
  deferred_ = false;
  emit_reply(ok, resp.view());
}

void RemoteController::run_lines(bool held) noexcept {
  for (usize ran = 0; running_ && ran < kLinesPerTick && !waiting(held); ++ran) {
    if (stop_now_) {  // a wait just ended in an error
      stop_script();
      break;
    }
    const auto line = next_line();
    if (!line) {
      running_ = false;
      if (!direct_)
        out_line("end");
      break;
    }
    run_line(*line);
    if (stop_now_) {
      stop_script();
      break;
    }
  }
}

void RemoteController::flush(platform::IFileSystem& fs) noexcept {
  const auto bytes_of_text = [](std::string_view text) noexcept {
    return std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size());
  };
  if (!direct_) {
    if (out_.empty())
      return;
    // Appended as it comes, so tools/remote.py sees each line while a script waits.
    (void)platform::ensure_dir_path(fs, kToolRemoteDir);
    (void)platform::append_file(fs, kToolOutPath, bytes_of_text(out_.view()));
    out_.clear();
    return;
  }
  // The script's answer, written once the script is done, or in parts when the next line might not
  // fit. The first write of an answer replaces remote_out.txt; everything after it is added.
  if (running_ && out_.size() <= kDirectShortMax)
    return;
  const auto write = [&](std::string_view text) noexcept {
    if (direct_written_) {
      (void)platform::append_file(fs, kRemoteOutPath, bytes_of_text(text));
    } else {
      (void)fs.create_dir(kSettingsDir);
      (void)fs.write_file(kRemoteOutPath, bytes_of_text(text));
      direct_written_ = true;
    }
  };
  if (direct_open_) {
    // An answer longer than kDirectShortMax, in one part or several (only such an answer is written
    // in parts), ends with a line "end", so a reader can tell it's whole.
    const bool long_answer = direct_written_ || out_.size() > kDirectShortMax;
    if (!out_.empty())
      write(out_.view());
    if (!running_) {
      if (long_answer)
        write("end\n");
      direct_open_ = false;
      direct_ended_ = long_answer;
    }
  } else if (!out_.empty()) {
    // Lines that come after the script has ended (a trace going on) are added behind the answer's end
    // line, which a shorter answer gets here.
    if (!direct_ended_) {
      write("end\n");
      direct_ended_ = true;
    }
    write(out_.view());
  }
  out_.clear();
}

// onerr stop: the script ends, and anything its last line left waiting.
void RemoteController::stop_script() noexcept {
  stop_now_ = false;
  running_ = false;
  wait_frames_ = 0;
  talk_.active = false;
  waiter_ = {};
  until_.kind = remote::Until::None;
  if (!direct_)
    out_line("end (onerr stop)");
}

void RemoteController::game_frame() noexcept {
  script_held_ = false;
  for (usize i = 0; i < kCommandCount; ++i) {
    if (fire_pending_[i]) {
      binds().fire(kCommandMeta[i].id, fire_pending_[i] - 1u);
      fire_pending_[i] = 0;
    }
  }
  if (input_frames_ > 0 && --input_frames_ == 0)
    input_off();
  if (wait_frames_ > 0)
    --wait_frames_;
  if (until_.kind != remote::Until::None) {
    --until_left_;
    ++until_waited_;
  }
  if (talk_.active)
    talk_frame();
  if (waiter_.step) {
    FixedString<512> said;
    auto sink = said.sink();
    bool ok = true;
    if (waiter_.step(true, sink, ok)) {
      waiter_ = {};
      emit_reply(ok, said.view());
    }
  }
  if (trace_left_ > 0) {  // this frame's, before any line of it runs
    trace_line();
    --trace_left_;
  }
}

void RemoteController::tick(platform::IFileSystem& fs, platform::InputArbitrator& arb,
                            bool held) noexcept {
  render::nvn_texdump_write();  // the dump the render thread made: written here, on the game's thread
  arb_ = &arb;
  fs_ = &fs;
  held_ = held;
  if (!core_settings().remote_control || !fs.is_mounted()) {  // no SD card: off too
    // What a script holds or has queued goes: its input would otherwise stay on the controller
    // ("for 0" for good, as nothing here counts it down). The script itself goes on when remote
    // control is on again.
    if (arb.remote_active)
      input_off();
    fire_pending_ = {};
    return;
  }
  if (!held)
    game_frame();
  const usize traced = out_.size();  // more than the trace's lines: the sender waits to read them
  bool ran = running_;
  if (stop_now_)
    stop_script();
  // A file taken here emptied the buffer first, so `traced` no longer counts what it holds.
  const bool took = !running_ && poll(fs);
  ran = ran || running_;
  run_lines(held);
  // A script that ended here is written out now, its answer complete, whatever a trace still adds.
  const bool ended = ran && !running_;
  if (took || out_.size() != traced || ended || trace_left_ <= 0 ||
      out_.size() > out_.capacity() - 512)
    flush(fs);
}

bool RemoteController::take_pause() noexcept {
  const bool wanted = pause_wanted_;
  pause_wanted_ = false;
  return wanted;
}

bool RemoteController::take_step() noexcept {
  if (steps_left_ <= 0)
    return false;
  --steps_left_;
  return true;
}

bool RemoteController::take_run() noexcept {
  const bool wanted = run_wanted_;
  run_wanted_ = false;
  return wanted;
}

void RemoteController::paused_by_tool() noexcept {
  tool_paused_at_ = game::frame_counter() + 1;
  if (!pause_wanted_)
    return;
  pause_wanted_ = false;
  if (pause_waiting_) {
    pause_waiting_ = false;
    result(true, "paused (a camera tool has the world stopped)");
  }
}

}  // namespace gz::app
