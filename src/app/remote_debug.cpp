#include "app/remote_debug.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>

#include "app/remote_args.hpp"
#include "core/binary.hpp"
#include "features/views/guardview.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "platform/memory.hpp"
#include "render/nvn_hook.hpp"

namespace gz::app::remote {

namespace {

constexpr usize kMaxNamed = 8;
constexpr i32 kMaxFound = 24;
constexpr u32 kCompScan = 0x800;
constexpr u32 kCompBytes = 0x2000;
constexpr u32 kInnerBytes = 0x200;
constexpr u32 kAttention = 0x578;
constexpr u32 kAttentionSlot = 0x1A70;
constexpr u32 kAttentionSender = 0x160;
constexpr u32 kActorId = 0x18;
constexpr u32 kBsaFlags = 0x24;
constexpr u32 kCompAs = 0x40;
constexpr u32 kAsSlotSize = 0x48;
constexpr u32 kHoldGuard = 0x10;
constexpr u32 kOwnerState = 0x70;
constexpr u32 kActorPre = 0x3D8;
constexpr u32 kPreInstance = 0x88;
constexpr usize kPokeMax = 16;

constinit std::array<uptr, kMaxNamed> g_named{};
constinit std::array<u8, kCompBytes> g_comp{};
constinit std::array<u8, kInnerBytes> g_inner{};

platform::IMemory* memory() noexcept {
  const auto& env = game::active_env();
  return env ? env.mem : nullptr;
}

// The 8-aligned pointer stored at addr, or 0.
uptr rd_ptr(platform::IMemory& mem, uptr addr) noexcept {
  const uptr p = game::read_ptr(&mem, addr);
  return (p & 7) ? 0 : p;
}

// "actor <name>": the addresses of the actors with that name (any state), their instance ids and
// the rails they walk, for findref and a debugger.
bool run_actor(std::string_view args, StringSink& out) noexcept {
  const std::string_view name = next_token(args);
  const usize n = name.empty() ? 0 : game::actors_named(name, g_named);
  platform::IMemory* mem = memory();
  for (usize i = 0; i < n; ++i) {
    // The instance id as stored ([[actor+0x3D8]+0x88]), not-set values included.
    const uptr pre = mem ? game::read_ptr(mem, g_named[i] + kActorPre) : 0;
    const u64 instance = pre && !(pre & 7) ? game::read_or<u64>(mem, pre + kPreInstance) : 0;
    reply_printf(out, true, "actor: %.*s %#lx instance %llu rails %d", pf_len(name), name.data(),
                 static_cast<unsigned long>(g_named[i]), static_cast<unsigned long long>(instance),
                 static_cast<int>(features::guardview_feature().rails_of(g_named[i])));
  }
  return reply_printf(out, n > 0, "actor: %d named %.*s", static_cast<int>(n), pf_len(name),
                      name.data());
}

// "attention": Link, his attention object ([[link+0x270]+0x578]) and what its do-action slot
// (+0x1A70) holds, for a debugger's watchpoint.
bool run_attention(std::string_view /*args*/, StringSink& out) noexcept {
  platform::IMemory* mem = memory();
  const uptr link = game::link_actor();
  const uptr comps = mem && link ? rd_ptr(*mem, link + game::off::kActorComponents) : 0;
  const uptr attention = comps ? rd_ptr(*mem, comps + kAttention) : 0;
  const uptr record = attention ? rd_ptr(*mem, attention + kAttentionSlot) : 0;
  const uptr target = record ? rd_ptr(*mem, record + 8) : 0;
  return reply_printf(
      out, true,
      "attention: link %#lx components %#lx attention %#lx slot %#lx record %#lx target %#lx main "
      "%#lx",
      static_cast<unsigned long>(link), static_cast<unsigned long>(comps),
      static_cast<unsigned long>(attention), static_cast<unsigned long>(attention + kAttentionSlot),
      static_cast<unsigned long>(record), static_cast<unsigned long>(target),
      static_cast<unsigned long>(game::active_env().main_base));
}

// "findref <hex>": where Link's components hold that value (an actor's address, say): each
// component [[link+0x270]+k] read 0x2000 bytes deep, and one more pointer down. For an actor's
// address also its components, its attention sender and its id.
bool run_findref(std::string_view args, StringSink& out) noexcept {
  platform::IMemory* mem = memory();
  const u64 value = parse_hex_prefix(next_token(args));
  const uptr link = game::link_actor();
  if (!value || !link || !mem ||
      !mem->is_mapped(link + game::off::kActorComponents, 8, platform::MemPerm::Read))
    return reply_err(out, "findref: a hex value, with Link there");
  const uptr components = game::read_ptr(mem, link + game::off::kActorComponents);
  std::array<u64, 4> values{value, 0, 0, 0};
  static constexpr std::array<const char*, 4> kWhat{"actor", "components", "sender", "id"};
  if (!(value & 7) && mem->is_mapped(value + game::off::kActorComponents, 8, platform::MemPerm::Read)) {
    values[1] = game::read_ptr(mem, value + game::off::kActorComponents);
    if (values[1] && mem->is_mapped(values[1] + kAttentionSender, 8, platform::MemPerm::Read))
      values[2] = game::read_ptr(mem, values[1] + kAttentionSender);
    values[3] = game::read_or<u32>(mem, value + kActorId);
  }
  i32 found = 0;
  for (u32 k = 0; k < kCompScan && found < kMaxFound; k += 8) {
    if (!mem->is_mapped(components + k, 8, platform::MemPerm::Read))
      break;
    const uptr c = game::read_ptr(mem, components + k);
    if (!c || (c & 7) || !mem->read_bytes(c, g_comp).has_value())
      continue;
    for (u32 o = 0; o < kCompBytes && found < kMaxFound; o += 4) {
      for (usize w = 0; w < values.size(); ++w) {
        if (!values[w])
          continue;
        const bool hit = w == 3 ? load_le<u32>(g_comp.data() + o) == static_cast<u32>(values[w])
                                : !(o & 7) && load_le<u64>(g_comp.data() + o) == values[w];
        if (hit) {
          reply_printf(out, true, "findref: %s at [comp+%#x]+%#x", kWhat[w], k, o);
          ++found;
        }
      }
      if (o & 7)
        continue;
      const u64 v = load_le<u64>(g_comp.data() + o);
      if (!v || (v & 7) || !mem->read_bytes(v, g_inner).has_value())
        continue;
      for (u32 p = 0; p < kInnerBytes && found < kMaxFound; p += 8)
        for (usize w = 0; w < 3; ++w)
          if (values[w] && load_le<u64>(g_inner.data() + p) == values[w]) {
            reply_printf(out, true, "findref: %s at [[comp+%#x]+%#x]+%#x", kWhat[w], k, o, p);
            ++found;
          }
    }
  }
  return reply_printf(out, true, "findref: %d found", found);
}

// "peek <hex address> [bytes]": memory as 8-byte words (up to 256 bytes).
bool run_peek(std::string_view args, StringSink& out) noexcept {
  platform::IMemory* mem = memory();
  const auto parsed = parse_u64(next_token(args), 16);
  if (!parsed)
    return reply_err(out, "peek: a hex address, then how many bytes (up to 256)");
  u64 addr = *parsed;
  i32 size = 64;
  if (const std::string_view count = next_token(args); !count.empty()) {
    const auto n = parse_int(count);
    if (!n || *n < 8 || *n > 256)
      return reply_err(out, "peek: a hex address, then how many bytes (up to 256)");
    size = *n;
  }
  addr &= ~static_cast<u64>(7);
  std::array<u8, 264> buf{};
  const usize want = (static_cast<usize>(size) + 7) & ~usize{7};
  if (!mem || !addr ||
      !mem->is_mapped(addr, static_cast<usize>(size), platform::MemPerm::Read) ||
      !mem->read_bytes(addr, std::span<u8>(buf.data(), want)).has_value())
    return reply_printf(out, false, "peek: %#llx isn't readable", static_cast<unsigned long long>(addr));
  for (i32 o = 0; o < size; o += 16) {
    const u64 q0 = load_le<u64>(buf.data() + o);
    if (o + 8 < size)
      reply_printf(out, true, "| +%#05x %016llx %016llx", static_cast<unsigned>(o),
                   static_cast<unsigned long long>(q0),
                   static_cast<unsigned long long>(load_le<u64>(buf.data() + o + 8)));
    else
      reply_printf(out, true, "| +%#05x %016llx", static_cast<unsigned>(o),
                   static_cast<unsigned long long>(q0));
  }
  return reply_printf(out, true, "peek %#llx %d", static_cast<unsigned long long>(addr), size);
}

// A poke value of `size` bytes: 0x hex (the bits as written) or decimal (a negative one as two's
// complement); nullopt when it isn't a number or doesn't fit.
constexpr std::optional<u64> parse_poke_int(std::string_view s, usize size) noexcept {
  const u64 bits = size == 8 ? ~u64{0} : (u64{1} << (size * 8)) - 1;
  if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    const auto v = parse_u64_core(s, 16);
    return v && *v <= bits ? v : std::nullopt;
  }
  const bool negative = !s.empty() && s[0] == '-';
  if (!s.empty() && (s[0] == '-' || s[0] == '+'))
    s.remove_prefix(1);
  const auto v = parse_u64_core(s, 10);
  if (!v || (negative ? *v > bits / 2 + 1 : *v > bits))
    return std::nullopt;
  return (negative ? 0 - *v : *v) & bits;
}

// A poke float: the digits as one integer divided once by a power of ten, which rounds correctly
// (both are exact doubles) for up to 15 digits. parse_decimal's digit-by-digit sum can be off in
// the last place, which an f64 shows; longer numbers fall back to it.
constexpr std::optional<f64> parse_poke_float(std::string_view s) noexcept {
  constexpr std::array<f64, 16> kTens{1e0, 1e1, 1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                      1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
  const bool negative = !s.empty() && s[0] == '-';
  u64 mantissa = 0;
  usize digits = 0, decimals = 0;
  bool point = false;
  for (const char c : sv_slice(s, !s.empty() && (s[0] == '-' || s[0] == '+') ? 1 : 0)) {
    if (c == '.' && !point) {
      point = true;
      continue;
    }
    if (c < '0' || c > '9')
      return std::nullopt;
    if (++digits > 15)
      return parse_decimal(s);
    decimals += point;
    mantissa = mantissa * 10 + static_cast<u64>(c - '0');
  }
  if (!digits)
    return std::nullopt;
  const f64 d = static_cast<f64>(mantissa) / kTens[decimals];
  return negative ? -d : d;
}

static_assert(parse_poke_int("0xff", 1) == 0xffu && !parse_poke_int("0x100", 1) &&
              !parse_poke_int("0x", 4) && !parse_poke_int("-0x1", 4));
static_assert(parse_poke_int("-128", 1) == 0x80u && !parse_poke_int("-129", 1) &&
              parse_poke_int("255", 1) == 0xffu && !parse_poke_int("256", 1));
static_assert(parse_poke_int("-1", 8) == ~u64{0} && !parse_poke_int("18446744073709551616", 8) &&
              !parse_poke_int("", 4) && !parse_poke_int("-", 4) && !parse_poke_int("+-1", 4));
static_assert(parse_poke_float("0.3") == 0.3 && parse_poke_float("-.25") == -0.25 &&
              parse_poke_float("123456.789") == 123456.789 && parse_poke_float("1") == 1.0 &&
              !parse_poke_float("") && !parse_poke_float("-") && !parse_poke_float(".") &&
              !parse_poke_float("1.2.3") && !parse_poke_float("1e5"));

// "poke <hex address> <u8|u16|u32|u64|f32|f64> <value>...": writes up to 16 values one after
// another from that address, aligned to the type, where the memory is writable; nothing is written
// if the line has an error. A row for each value says what was there and what is now. For setting
// a value the game keeps, such as its random generator's state.
bool run_poke(std::string_view args, StringSink& out) noexcept {
  static constexpr std::string_view kUsage =
      "poke: a hex address, a type (u8 u16 u32 u64 f32 f64), then 1 to 16 values";
  platform::IMemory* mem = memory();
  const auto addr = parse_u64(next_token(args), 16);
  const std::string_view type = next_token(args);
  const bool is_f32 = iequals(type, "f32"), is_f64 = iequals(type, "f64");
  const usize size = iequals(type, "u8")                ? 1
                     : iequals(type, "u16")             ? 2
                     : iequals(type, "u32") || is_f32   ? 4
                     : iequals(type, "u64") || is_f64   ? 8
                                                        : 0;
  if (!addr || !size)
    return reply_err(out, kUsage);
  std::array<u64, kPokeMax> values{};
  usize n = 0;
  for (std::string_view word = next_token(args); !word.empty(); word = next_token(args)) {
    if (n == kPokeMax)
      return reply_err(out, kUsage);
    if (is_f32 || is_f64) {
      const auto d = parse_poke_float(word);
      if (!d)
        return reply_err(out, "poke: ", word, " isn't a number");
      values[n++] = is_f64 ? std::bit_cast<u64>(*d) : std::bit_cast<u32>(static_cast<f32>(*d));
    } else {
      const auto v = parse_poke_int(word, size);
      if (!v)
        return reply_err(out, "poke: ", word, " doesn't fit in ", type);
      values[n++] = *v;
    }
  }
  if (!n)
    return reply_err(out, kUsage);
  const auto shown = static_cast<unsigned long long>(*addr);
  if (*addr % size)
    return reply_printf(out, false, "poke: %#llx isn't aligned to %.*s", shown, pf_len(type),
                        type.data());
  if (!mem || !*addr || !mem->is_mapped(*addr, n * size, platform::MemPerm::ReadWrite))
    return reply_printf(out, false, "poke: %#llx isn't writable", shown);
  for (usize i = 0; i < n; ++i) {
    const uptr at = static_cast<uptr>(*addr) + i * size;
    std::array<u8, 8> was{}, now{};
    std::array<u8, 8> value{};
    store_le(value.data(), values[i]);
    if (!mem->read_bytes(at, std::span(was).first(size)).has_value() ||
        !mem->write_bytes(at, std::span<const u8>(value).first(size)).has_value() ||
        !mem->read_bytes(at, std::span(now).first(size)).has_value())
      return reply_printf(out, false, "poke: %#llx isn't writable",
                          static_cast<unsigned long long>(at));
    const u64 w = load_le<u64>(was.data()), v = load_le<u64>(now.data());
    if (is_f64)
      reply_printf(out, true, "| %#llx was %.17g now %.17g", static_cast<unsigned long long>(at),
                   std::bit_cast<f64>(w), std::bit_cast<f64>(v));
    else if (is_f32)
      reply_printf(out, true, "| %#llx was %.9g now %.9g", static_cast<unsigned long long>(at),
                   static_cast<f64>(std::bit_cast<f32>(static_cast<u32>(w))),
                   static_cast<f64>(std::bit_cast<f32>(static_cast<u32>(v))));
    else
      reply_printf(out, true, "| %#llx was %#llx now %#llx", static_cast<unsigned long long>(at),
                   static_cast<unsigned long long>(w), static_cast<unsigned long long>(v));
  }
  return reply_printf(out, true, "poke %#llx %.*s %d", shown, pf_len(type), type.data(),
                      static_cast<int>(n));
}

// "nohit <owner hex> <0|1>": a body's ForceNoHit.
bool run_nohit(std::string_view args, StringSink& out) noexcept {
  platform::IMemory* mem = memory();
  const u64 owner = parse_hex_prefix(next_token(args));
  const auto on = parse_int(trim_ascii(args));
  if (!mem || !owner || !mem->is_mapped(owner + kOwnerState, 8, platform::MemPerm::Read) || !on ||
      *on < 0 || *on > 1 ||
      !game::cct_force_no_hit(game::CctHandles{.body = owner}, *on != 0)) {
    return reply_err(out, "nohit: a body owner (hex), then 0 or 1");
  }
  return reply_printf(out, true, "nohit %#llx %d", static_cast<unsigned long long>(owner), *on);
}

// "guardbits <actor name>": an actor's BSA flags (bit 5 guard), which of its animation slots hold
// a guard event, its facing and its life.
bool run_guardbits(std::string_view args, StringSink& out) noexcept {
  platform::IMemory* mem = memory();
  const std::string_view name = next_token(args);
  const usize n = (mem && !name.empty()) ? game::actors_named(name, g_named) : 0;
  for (usize i = 0; i < n; ++i) {
    const uptr actor = g_named[i];
    const uptr comps = game::read_ptr(mem, actor + game::off::kActorComponents);
    const uptr bsa = comps ? game::read_ptr(mem, comps + game::off::kCompActions) : 0;
    const u32 flags = bsa ? game::read_or<u32>(mem, bsa + kBsaFlags) : 0;
    const f32 rot2 = game::read_or<f32>(mem, actor + game::off::kActorRot + 2 * 4);
    const f32 rot8 = game::read_or<f32>(mem, actor + game::off::kActorRot + 8 * 4);
    f64 yaw = std::atan2(rot2, rot8) * 57.29578f;
    const uptr as = comps ? game::read_ptr(mem, comps + kCompAs) : 0;
    const uptr a1 = as ? game::read_ptr(mem, as + 0x18) : 0;
    const uptr ctl = a1 ? game::read_ptr(mem, a1 + 0x18) : 0;
    const u32 n_slots = ctl ? game::read_or<u32>(mem, ctl + 0x18) : 0;
    const uptr slots = ctl ? game::read_ptr(mem, ctl + 0x20) : 0;
    u32 holds = 0;
    for (u32 k = 0; slots && k < n_slots && k < 8; ++k) {
      const uptr e = game::read_ptr(mem, slots + k * kAsSlotSize);
      const uptr h = e ? game::read_ptr(mem, e + 0x58) : 0;
      if (h && (game::read_or<u32>(mem, h + 0x40) & kHoldGuard))
        holds |= 1u << k;
    }
    game::ActorInfo a{};
    const bool got = game::actor_read(actor, a);
    reply_printf(out, true,
                 "guardbits %#lx: bsa %#lx flags %#x guard %d, as slots %u guard holds %#x, facing "
                 "%.1f, life %d at %.2f %.2f",
                 static_cast<unsigned long>(actor), static_cast<unsigned long>(bsa), flags,
                 static_cast<int>((flags >> 5) & 1), n_slots, holds, yaw < 0 ? yaw + 360 : yaw,
                 got && a.has_life ? a.hp : -1, got ? static_cast<double>(a.pos.x) : 0.0,
                 got ? static_cast<double>(a.pos.z) : 0.0);
  }
  return reply_printf(out, true, "guardbits: %d", static_cast<int>(n));
}

// "hudtest <hex target> [<hex cmd> <nth bind>] | on | off".
bool run_hudtest(std::string_view args, StringSink& out) noexcept {
  static constinit uptr g_cmd = 0;
  static constinit int g_bind = 0;
  const std::string_view what = next_token(args);
  uptr target = 0;
  if (!iequals(what, "off") && !iequals(what, "on")) {
    target = static_cast<uptr>(parse_hex_prefix(what));
    const std::string_view cmd = next_token(args);
    g_cmd = cmd.empty() ? 0 : static_cast<uptr>(parse_hex_prefix(cmd));
    g_bind = parse_int(next_token(args)).value_or(0);
  }
  render::nvn_set_hud_test(target, g_cmd, target && g_bind > 0 ? g_bind : 0);
  return reply_printf(out, true, "hudtest %#lx %#lx %d", static_cast<unsigned long>(target),
                      static_cast<unsigned long>(g_cmd), g_bind);
}

bool run_rtbinds(std::string_view /*args*/, StringSink& out) noexcept {
  std::array<uptr, 16> cmds{};
  std::array<int, 16> runs{};
  const usize n = render::nvn_hud_binds(cmds, runs);
  for (usize i = 0; i < n; ++i)
    reply_printf(out, true, "rtbinds: cmd %#lx: %d binds", static_cast<unsigned long>(cmds[i]),
                 runs[i]);
  reply_printf(out, true, "rtbinds: %d command buffers", static_cast<int>(n));
  static constinit FixedString<3072> log{};
  log.clear();
  auto ls = log.sink();
  render::nvn_hud_bind_log(ls);
  std::string_view text = log.view();
  while (!text.empty()) {
    const usize nl = text.find('\n');
    out.cat("rtbinds: ", sv_slice(text, 0, nl), '\n');
    text = nl == std::string_view::npos ? std::string_view{} : sv_slice(text, nl + 1);
  }
  return true;
}

}  // namespace

std::span<const RemoteVerb> debug_verbs() noexcept {
  static constexpr std::array<RemoteVerb, 9> kVerbs{{
    {"actor", run_actor},
    {"attention", run_attention},
    {"findref", run_findref},
    {"peek", run_peek},
    {"poke", run_poke},
    {"nohit", run_nohit},
    {"guardbits", run_guardbits},
    {"hudtest", run_hudtest},
    {"rtbinds", run_rtbinds},
  }};
  return kVerbs;
}

}  // namespace gz::app::remote
