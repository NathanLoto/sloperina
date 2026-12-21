// Memfiles: snapshots backed by GameDataMgr's in-memory serializer and deserializer.
//
// A load is a fast in-place reload (ResetGimmick) on the same map and age, or else a silent full
// reload that touches live GameData only after the game has accepted and started the map change.
#include "features/saves/memfile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "app/binds.hpp"
#include "app/lang.hpp"
#include "app/remote_args.hpp"
#include "app/runtime.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "core/version.hpp"
#include "features/link/age.hpp"
#include "features/saves/memfile_actors.hpp"
#include "features/scene/eventskip.hpp"
#include "features/scene/quests.hpp"
#include "features/scene/warp.hpp"
#include "game/actors.hpp"
#include "game/env.hpp"
#include "game/events.hpp"
#include "game/gamedata.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "game/phive.hpp"
#include "game/pouch.hpp"
#include "game/world.hpp"
#include "platform/fs.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

#include "game/generated/flagnames.h"
#include "game/generated/memfilefields.h"

namespace gz::features {

namespace {

using platform::MemPerm;

// --- GameData field hashes ---------------------------------------------------------------------

constexpr u32 kFIsChildhood = 0xCEA220D3u;        // Sequence_IsChildhood
constexpr u32 kFIsLoadingBanc = 0xEF2B60C2u;      // Sequence_IsLoadingBanc
constexpr u32 kFMagic = 0x76B18200u;              // PlayerStatus.MP
constexpr u32 kFReqResetGimmick = 0x3FC35576u;    // DebugParam.IsRequestedResetGimmick
constexpr u32 kFResetGimmickOpt = 0x37B1DAC9u;    // Sequence_ResetGimmickOption
constexpr u32 kFAlreadyResetLoad = 0x8CD71F3Au;   // Sequence_IsAlreadyResetForLoadSave
constexpr u32 kFSetChildManually = 0x86724737u;   // DebugParam.IsSetChildhoodManually
constexpr u32 kFOverrideTraverse = 0x7325CE62u;   // DebugParam.IsOverrideTraversePos
constexpr u32 kFOverrideTraversePos = 0x527FA715u;  // DebugParam.OverrideTraversePos
constexpr u32 kFIsGameOver = 0x2FD0BC6Cu;         // IsGameOverTrig
constexpr u32 kFPrePause = 0xBF5BF25Fu;           // Sequence_IsPreGamePause
constexpr u32 kFPrePauseRequests = 0xEF935C2Du;   // Sequence_PreGamePauseRequestCount
constexpr u32 kFFwBanc = 0xB09FBD99u;             // WarpPoint_FaroreWind.BancName
constexpr u32 kFFwPos = 0xBEB37B31u;              // WarpPoint_FaroreWind.Pos

// --- GameDataMgr save descriptor (1.0.0 & 1.1.1) -------------------------------------------------

constexpr u32 kGdMgrFileCount = 0xCC0u;
constexpr u32 kGdMgrFilesPtr = 0xCC8u;
constexpr u32 kGdMgrActiveSaves = 0xD0Cu;
constexpr u32 kGdMgrSyncBusy = 0xD10u;
constexpr u32 kGdDescStride = 0x80u;
constexpr u32 kGdDescBufSize = 0x50u;
constexpr u32 kGdDescWritten = 0x58u;
constexpr u32 kGdDescSaveBuf = 0x60u;
constexpr u32 kGdDescFlags = 0x78u;
constexpr u32 kGdDescLoadOk = 0x7Au;
constexpr u8 kGdFlagSaveReq = 0x01u;
constexpr u8 kGdFlagLoadReq = 0x02u;
constexpr u8 kGdFlagSaveWork = 0x04u;

// --- timings & limits ----------------------------------------------------------------------------

constexpr i32 kFps = static_cast<i32>(kGameFps);
constexpr i32 kSaveReqTimeout = 60;
constexpr i32 kSaveWaitTimeout = 180;
constexpr i32 kGdLoadTimeout = 120;
constexpr i32 kFastMoveTimeout = 15;
constexpr i32 kFastMoveRetry = 3;
constexpr i32 kResetTimeout = 180;
constexpr i32 kEventCancelTimeout = 5 * kFps;
constexpr i32 kLoadStartTimeout = 10 * kFps;
constexpr i32 kArrivalTimeout = 60 * kFps;
constexpr i32 kSettleTimeout = 2 * kFps;
constexpr i32 kQuietFrames = 3;
constexpr i32 kMoveTimeout = kFps;
constexpr i32 kMoveRetryEvery = 4;
constexpr i32 kCameraWait = 5 * kFps;
constexpr i32 kCameraWriteFrames = 10;
constexpr i32 kCameraSettleMax = kFps;
constexpr f32 kCameraNear = 0.1f;
constexpr f32 kCameraStill = 0.01f;
constexpr i32 kCameraGuard = 4 * kFps;
constexpr i32 kCameraReapplies = 3;
constexpr f32 kCameraTurned = 5.0f;
constexpr i32 kActorRestoreFrames = 4;
constexpr i32 kNamesLogged = 24;
constexpr u32 kMaxObjects = 0x10000u;
constexpr uptr kMainCodeSize = 0x3C80000u;

// --- session-field kinds -------------------------------------------------------------------------

constexpr std::array<const char*, static_cast<usize>(SessionKind::Count)> kKindNames = {
    "int", "bool", "float", "enum", "string", "uint", "vector3",
};
constexpr std::array<u8, static_cast<usize>(SessionKind::Count)> kKindWidth = {4, 1, 4, 4, kGdStrLen, 4, 12};

constexpr u32 kGdUintType = 0x788u;
constexpr u32 kGdUintStride = 0x28u;
constexpr u32 kGdUintValue = 0x1Cu;
constexpr u32 kGdUintKnown = 0x3F8D9D86u;
constexpr u32 kGdVec3Known = 0x8773F02Du;
constexpr u32 kGdFieldSaveFile = 0x10u;  // s32: -1 not saved
constexpr usize kSessionScalarsMax = 1024;
constexpr usize kSessionStrsMax = 128;

// --- Link's components ---------------------------------------------------------------------------

constexpr u32 kNayruLeft = 0x1634u;  // f32 frames left; the barrier is on while above kNayruEps
constexpr u32 kNayruTotal = 0x1638u;
constexpr u32 kNayruMark = 0x163Cu;  // -1.0 whenever it's set or reset
constexpr f32 kNayruEps = 1.19e-7f;

constexpr u32 kSceneSequence = 0;
constexpr u32 kSceneAutoSave = 12;
constexpr u32 kSceneMinigame = 18;
constexpr u32 kSceneTimer = 19;
constexpr u32 kSceneWarpMgr = 22;
constexpr u32 kAutoSaveSlotB = 0x178u;
constexpr u32 kAutoSaveSlotA = 0x198u;
constexpr u32 kPlayerRestart = 0x18A4u;
constexpr u32 kPlayerFallOrig = 0x18D4u;
constexpr u32 kPlayerFallPeak = 0x18E0u;
constexpr u32 kPlayerJsHeight = 0x18E8u;
constexpr u32 kPlayerFallDist = 0x190Cu;
constexpr u32 kBaseFallOrig = 0x1898u;
constexpr u32 kBaseFallDist = 0x189Cu;
constexpr u32 kProbePos = 0xE0u;
constexpr u32 kProbeCRecords = 0x950u;
constexpr u32 kProbeCRecBytes = 0x240u;
constexpr u32 kProbeCMaxLevel = 0xB90u;
constexpr u32 kProbeCOrigin = 0xB94u;
constexpr u32 kProbeCPoint = 0xBA0u;
constexpr u32 kProbeCCell = 0xBACu;
constexpr u32 kProbeCFace = 0xBB8u;
constexpr u32 kProbeCHit = 0xBBCu;
constexpr u32 kProbeCExtraFlg = 0xBC0u;
constexpr u32 kProbeCExtraCnt = 0xD48u;
constexpr u32 kProbeCDist3 = 0x1158u;
constexpr u32 kProbeCDist2 = 0x115Cu;
constexpr u32 kProbeCPhase = 0x1160u;
constexpr usize kProbeMapSize = 0x1168u;
constexpr f32 kProbeDefaultDy = 0.585f;
constexpr u32 kProbeFltMax = 0x7F7FFFFFu;
constexpr u32 kPlayerGndFlags = 0x13D0u;
constexpr u32 kPlayerGndFar = 0x2000000u;

// --- Main.module's ResetGimmick transition (FINDINGS 9.19) ---------------------------------------

constexpr u32 kMainAinbSize = 11395u;
constexpr u32 kMainAinbResetTo = 0x1204u;  // s32 node index: 15 in the file, 23 patched
constexpr u32 kSeqHolders = 0xE8u;
constexpr u32 kSeqHoldersMax = 16;
constexpr u32 kHolderController = 0x18u;
constexpr u32 kCtrlDefCount = 0x168u;
constexpr u32 kCtrlDefs = 0x170u;
constexpr u32 kCtrlDefsMax = 0x15Eu;
constexpr u32 kDefFile = 0x10u;
constexpr std::array<u8, 0x40> kMainAinbHead = {
    0x41, 0x49, 0x42, 0x20, 0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x24, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xfc, 0x08, 0x00, 0x00, 0x60, 0x27, 0x00, 0x00, 0x5c, 0x27, 0x00, 0x00, 0x58, 0x22, 0x00, 0x00,
    0x6c, 0x26, 0x00, 0x00, 0x98, 0x24, 0x00, 0x00, 0x6c, 0x26, 0x00, 0x00, 0x58, 0x22, 0x00, 0x00,
};
// The transition plug's context: index 15, then 7 (its transition entry) and the next plug's 4.
constexpr std::array<u8, 12> kMainAinbResetPlug = {0x0f, 0, 0, 0, 0x07, 0, 0, 0, 0x04, 0, 0, 0};

constinit MemfileStore g_memfile_store{};

// 4 MiB pool kept outside MemfileFeature so its zero-initialized backing stays in .bss.
constinit MemfilePool g_memfile_pool{};

constinit const MemfileCoreHooks* g_hooks = nullptr;

constinit std::array<SessionScalar, kSessionScalarsMax> g_cap_scalars{};
constinit std::array<SessionStr, kSessionStrsMax> g_cap_strs{};

// --- small helpers -------------------------------------------------------------------------------

platform::IMemory& mem() noexcept { return *game::active_env().mem; }

uptr ptr(uptr addr) noexcept { return mem().read_ptr(addr).value_or(0); }

bool mapped(uptr addr, usize n, bool write = false) noexcept {
  return mem().is_mapped(addr, n, write ? platform::MemPerms{MemPerm::ReadWrite} : MemPerm::Read);
}

bool bytes_equal(const void* a, const void* b, usize n) noexcept { return std::memcmp(a, b, n) == 0; }

bool finite_vec3(const std::array<f32, 3>& v) noexcept {
  return std::ranges::all_of(v, [](f32 f) { return f == f && f <= 1e30f && f >= -1e30f; });
}

uptr link_actor() noexcept { return g_hooks && g_hooks->link_actor ? g_hooks->link_actor() : game::link_actor(); }

std::optional<Vec3> link_pos() noexcept {
  return g_hooks && g_hooks->link_pos ? g_hooks->link_pos() : game::link_drawn_pos();
}

std::optional<game::LinkFacing> link_facing() noexcept {
  return g_hooks && g_hooks->link_facing ? g_hooks->link_facing() : game::link_facing();
}

bool in_cutscene() noexcept { return g_hooks && g_hooks->in_cutscene ? g_hooks->in_cutscene() : game::event_running(); }

// What the silent warp has come to (a test's hooks may say instead).
enum class WarpState : u8 { None, Starting, Armed, Done, Abandoned };

std::optional<WarpState> hooked_warp_state() noexcept {
  if (g_hooks && g_hooks->warp_state)
    return static_cast<WarpState>(g_hooks->warp_state());
  return std::nullopt;
}

bool warp_pending() noexcept {
  if (const auto w = hooked_warp_state())
    return *w == WarpState::Starting || *w == WarpState::Armed;
  return warp_feature().pending();
}
bool warp_requested() noexcept {
  if (const auto w = hooked_warp_state())
    return *w == WarpState::Starting || *w == WarpState::Done;
  return warp_feature().requested();
}
bool warp_abandoned() noexcept {
  if (const auto w = hooked_warp_state())
    return *w == WarpState::Abandoned;
  return warp_feature().abandoned();
}

bool request_gd_save(uptr mgr, void* buf) noexcept {
  if (g_hooks && g_hooks->request_save)
    return g_hooks->request_save(mgr, buf);
  const auto& env = game::active_env();
  return game::call_game<bool(void*, void*, int)>(env.main_base, env.build->gd_request_save,
                                                  reinterpret_cast<void*>(mgr), buf, 0);
}

bool request_gd_load(uptr mgr, const void* buf) noexcept {
  if (g_hooks && g_hooks->request_load)
    return g_hooks->request_load(mgr, buf);
  const auto& env = game::active_env();
  return game::call_game<bool(void*, const void*, int)>(env.main_base, env.build->gd_request_load,
                                                        reinterpret_cast<void*>(mgr), buf, 0);
}

bool teleport(Vec3 to, const f32* rotation) noexcept {
  return g_hooks && g_hooks->teleport ? g_hooks->teleport(to, rotation) : game::cct_teleport(to, rotation);
}

// Descriptor 0 inside GameDataMgr, writable, with a plausible buffer size; or 0.
uptr gd_file0_desc(uptr* mgr_out, u32* buf_size_out) noexcept {
  const auto gd = game::active_gamedata();
  const uptr mgr = gd ? gd->manager() : 0;
  if (!mgr || !mapped(mgr + kGdMgrFileCount, 0x58))
    return 0;
  const u32 count = mem().read<u32>(mgr + kGdMgrFileCount).value_or(0);
  const uptr files = ptr(mgr + kGdMgrFilesPtr);
  if (!count || !files || (files & 7u) || !mapped(files, kGdDescStride, true))
    return 0;
  const u32 buf_size = mem().read<u32>(files + kGdDescBufSize).value_or(0);
  if (buf_size < 64u || buf_size > kGdMaxSaveBuf)
    return 0;
  if (mgr_out)
    *mgr_out = mgr;
  if (buf_size_out)
    *buf_size_out = buf_size;
  return files;
}

u8 desc_u8(uptr desc0, u32 off) noexcept { return mem().read<u8>(desc0 + off).value_or(0); }

// --- WorldMgr & NaviMgr --------------------------------------------------------------------------

uptr world_manager() noexcept {
  const uptr wm = game::world_manager();
  return wm && mapped(wm + 0x578u, 8) ? wm : 0;
}

void world_hook(u32 fn_off) noexcept {
  const auto& env = game::active_env();
  if (const uptr wm = world_manager(); wm && fn_off)
    game::call_game<void(uptr)>(env.main_base, fn_off, wm);
}

void navi_on_load() noexcept {
  const auto& env = game::active_env();
  if (!env.build->navi_scene_ptr || !env.build->navi_get || !env.build->navi_on_load)
    return;
  const uptr holder = ptr(env.main_base + env.build->navi_scene_ptr);
  const uptr scene = holder ? ptr(holder) : 0;
  if (!scene || !mapped(scene, 0x4A0))
    return;
  const uptr navi = game::call_game<uptr(uptr)>(env.main_base, env.build->navi_get, scene);
  if (navi && mapped(navi, 8))
    game::call_game<void(uptr)>(env.main_base, env.build->navi_on_load, navi);
}

// The quests' stages: the ChallengeMgr keeps its own copy and re-reads GameData only on a load.
void quests_resync() noexcept {
  if (!quests_feature().sync_on_load())
    platform::log_printf("memfiles: quest manager not resynced (not known or not ready)");
}

// --- session fields (hash-keyed, save_file == -1) ------------------------------------------------

struct KindTable {
  game::GdTypeEntry t{};
  u32 stride = 0;
  u32 value_off = 0;
};

std::optional<KindTable> kind_type(const game::GameData& gd, SessionKind k) noexcept {
  KindTable kt{};
  std::optional<game::GdTypeEntry> t;
  if (k == SessionKind::Str) {
    t = gd.read_type(game::GdKind::String64);
    kt.stride = game::GameData::layout(game::GdKind::String64).stride;
  } else if (k == SessionKind::Uint || k == SessionKind::Vec3) {
    const bool u = k == SessionKind::Uint;
    t = gd.read_type_at(u ? kGdUintType : game::kGdVec3Type);
    kt.stride = u ? kGdUintStride : game::kGdVec3Stride;
    kt.value_off = u ? kGdUintValue : game::kGdVec3ValOff;
    if (t && !gd.lookup_index(*t, u ? kGdUintKnown : kGdVec3Known))
      t.reset();
  } else {
    const auto gk = k == SessionKind::Int     ? game::GdKind::Int
                    : k == SessionKind::Bool  ? game::GdKind::Bool
                    : k == SessionKind::Float ? game::GdKind::Float
                                              : game::GdKind::Enum;
    t = gd.read_type(gk);
    const auto lay = game::GameData::layout(gk);
    kt.stride = lay.stride;
    kt.value_off = lay.value_off;
  }
  if (!t || !t->count || t->count > kMaxObjects ||
      !mapped(t->objects, static_cast<usize>(t->count) * kt.stride, true)) {
    return std::nullopt;
  }
  if (t->count > 1 && ptr(t->objects) != ptr(t->objects + kt.stride))
    return std::nullopt;
  kt.t = *t;
  return kt;
}

// Where object `i`'s value is (for strings, the text), or 0.
uptr value_at(SessionKind k, const KindTable& kt, u32 i) noexcept {
  if (k != SessionKind::Str)
    return kt.t.objects + static_cast<usize>(i) * kt.stride + kt.value_off;
  if (i >= kt.t.count)
    return 0;
  const auto lay = game::GameData::layout(game::GdKind::String64);
  const uptr field = kt.t.objects + static_cast<usize>(i) * lay.stride + lay.value_off;
  const uptr text = ptr(field);
  const u32 capacity = mem().read<u32>(field + sizeof(uptr)).value_or(0);
  if (!text || capacity < kGdStrLen || !mapped(text, kGdStrLen, true))
    return 0;
  return text;
}

const memfilefield_t* find_memfile_field(u32 hash) noexcept {
  int lo = 0, hi = memfilefields_count - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    if (memfilefields[mid].hash == hash)
      return &memfilefields[mid];
    if (memfilefields[mid].hash < hash)
      lo = mid + 1;
    else
      hi = mid - 1;
  }
  return nullptr;
}

const char* field_name(u32 hash) noexcept {
  if (const char* name = flagname(hash))
    return name;
  const auto* f = find_memfile_field(hash);
  return f ? static_cast<const char*>(f->name) : nullptr;
}

enum class Cap : u8 { Ok, OutOfMemory, BadGameData };

Cap capture_session(MemfileSlot& st) noexcept {
  const auto gd = game::active_gamedata();
  if (!gd)
    return Cap::BadGameData;
  u32 scalar_n = 0, str_n = 0;
  u32 scalar_cap = memfilefields_count > 0 ? static_cast<u32>(memfilefields_count) : 0u;
  if (scalar_cap > kSessionScalarsMax)
    scalar_cap = kSessionScalarsMax;
  for (u8 ki = 0; ki < std::to_underlying(SessionKind::Count); ki++) {
    const auto k = static_cast<SessionKind>(ki);
    const auto kt = kind_type(*gd, k);
    if (!kt) {
      if (k == SessionKind::Uint || k == SessionKind::Vec3)
        continue;
      platform::log_printf("memfile save: session %s table unreadable", kKindNames[ki]);
      return Cap::BadGameData;
    }
    for (u32 s_i = 0; s_i < kt->t.table_size; s_i++) {
      const u32 hash = mem().read<u32>(kt->t.table + 8u * s_i).value_or(0);
      const u32 idx = mem().read<u32>(kt->t.table + 8u * s_i + 4u).value_or(~0u);
      if (!hash || idx >= kt->t.count ||
          mem().read<i32>(kt->t.objects + static_cast<usize>(idx) * kt->stride + kGdFieldSaveFile).value_or(0) != -1 ||
          !find_memfile_field(hash)) {
        continue;
      }
      const uptr v = value_at(k, *kt, idx);
      if (!v)
        continue;
      if (k == SessionKind::Str) {
        if (str_n < kSessionStrsMax) {
          auto& e = g_cap_strs[str_n++];
          e.hash = hash;
          (void)mem().read_bytes(v, {reinterpret_cast<u8*>(e.val.data()), kGdStrLen});
          e.val[kGdStrLen - 1] = 0;
        }
      } else if (scalar_n < scalar_cap) {
        auto& e = g_cap_scalars[scalar_n++];
        e.hash = hash;
        e.kind = ki;
        e.width = kKindWidth[ki];
        e.val.fill(0);
        (void)mem().read_bytes(v, {e.val.data(), e.width});
      }
    }
  }
  if (scalar_n) {
    const usize bytes = scalar_n * sizeof(SessionScalar);
    st.s_scalars = MemfileBuf::alloc(g_memfile_pool, bytes);
    if (!st.s_scalars) {
      platform::log_printf("memfile save: out of pool memory for %u session scalars (%u bytes, %u KiB free)",
                           static_cast<unsigned>(scalar_n), static_cast<unsigned>(bytes),
                           static_cast<unsigned>(g_memfile_pool.free_bytes() >> 10));
      return Cap::OutOfMemory;
    }
    std::memcpy(st.s_scalars.data(), g_cap_scalars.data(), bytes);
    st.s_scalar_count = scalar_n;
  }
  if (str_n) {
    const usize bytes = str_n * sizeof(SessionStr);
    st.s_strs = MemfileBuf::alloc(g_memfile_pool, bytes);
    if (!st.s_strs) {
      platform::log_printf("memfile save: out of pool memory for %u session strings (%u bytes, %u KiB free)",
                           static_cast<unsigned>(str_n), static_cast<unsigned>(bytes),
                           static_cast<unsigned>(g_memfile_pool.free_bytes() >> 10));
      return Cap::OutOfMemory;
    }
    std::memcpy(st.s_strs.data(), g_cap_strs.data(), bytes);
    st.s_str_count = str_n;
  }
  return Cap::Ok;
}

void log_restored_field(u8 k, u32 hash, i32& logged) noexcept {
  if (logged >= kNamesLogged)
    return;
  if (const char* name = field_name(hash))
    platform::log_printf("  %s %s", kKindNames[k], name);
  else
    platform::log_printf("  %s %08x", kKindNames[k], static_cast<unsigned>(hash));
  logged++;
}

// Each saved value and its shadow, written raw where they differ from the live one.
u32 restore_session(const MemfileSlot& st, usize slot_idx) noexcept {
  const auto gd = game::active_gamedata();
  if (!gd)
    return 0;
  u32 total = 0;
  i32 logged = 0;
  std::array<std::optional<KindTable>, std::to_underlying(SessionKind::Count)> types{};
  for (u8 k = 0; k < types.size(); k++)
    types[k] = kind_type(*gd, static_cast<SessionKind>(k));

  const auto* scalars = st.s_scalars.as<SessionScalar>();
  for (u32 i = 0; scalars && i < st.s_scalar_count; i++) {
    const auto& e = scalars[i];
    if (e.kind >= types.size() || e.width > e.val.size() || !types[e.kind])
      continue;
    const auto& kt = *types[e.kind];
    const auto idx = gd->lookup_index(kt.t, e.hash);
    if (!idx || *idx >= kt.t.count)
      continue;
    const uptr v = value_at(static_cast<SessionKind>(e.kind), kt, *idx);
    std::array<u8, 12> now{};
    if (!v || !mem().read_bytes(v, {now.data(), e.width}) || bytes_equal(now.data(), e.val.data(), e.width))
      continue;
    (void)mem().write_bytes(v, {e.val.data(), e.width});
    (void)mem().write_bytes(v + e.width, {e.val.data(), e.width});
    log_restored_field(e.kind, e.hash, logged);
    total++;
  }
  constexpr usize kStr = std::to_underlying(SessionKind::Str);
  if (types[kStr]) {
    const auto* strs = st.s_strs.as<SessionStr>();
    for (u32 i = 0; strs && i < st.s_str_count; i++) {
      const auto& e = strs[i];
      const auto idx = gd->lookup_index(types[kStr]->t, e.hash);
      if (!idx)
        continue;
      const uptr v = value_at(SessionKind::Str, *types[kStr], *idx);
      std::array<char, kGdStrLen> now{};
      if (!v || !mem().read_bytes(v, {reinterpret_cast<u8*>(now.data()), kGdStrLen}) ||
          bytes_equal(now.data(), e.val.data(), kGdStrLen)) {
        continue;
      }
      std::array<char, kGdStrLen> val = e.val;
      val[kGdStrLen - 1] = 0;
      (void)mem().write_bytes(v, {reinterpret_cast<const u8*>(val.data()), kGdStrLen});
      log_restored_field(std::to_underlying(SessionKind::Str), e.hash, logged);
      total++;
    }
  }
  platform::log_printf("memfile %d load: %u session fields restored", static_cast<int>(slot_idx + 1),
                       static_cast<unsigned>(total));
  if (total > static_cast<u32>(logged) && logged)
    platform::log_printf("  ... and %u more", static_cast<unsigned>(total - static_cast<u32>(logged)));
  return total;
}

// --- load overrides ------------------------------------------------------------------------------

void arm_load_overrides(const MemfileSlot& st) noexcept {
  const auto gd = game::active_gamedata();
  if (!gd)
    return;
  (void)gd->set_bool(kFAlreadyResetLoad, true);
  (void)gd->set_bool(kFSetChildManually, true);
  if (st.have_pos) {
    (void)gd->set_vec3(kFOverrideTraversePos,
                       Vec3{static_cast<f32>(st.x), static_cast<f32>(st.y), static_cast<f32>(st.z)});
    (void)gd->set_bool(kFOverrideTraverse, true);
  } else {
    (void)gd->set_bool(kFOverrideTraverse, false);
  }
}

void clear_overrides() noexcept {
  const auto gd = game::active_gamedata();
  if (!gd)
    return;
  (void)gd->set_bool(kFOverrideTraverse, false);
  (void)gd->set_bool(kFSetChildManually, false);
  (void)gd->set_bool(kFAlreadyResetLoad, false);
  (void)gd->set_bool(kFReqResetGimmick, false);
}

void clear_boot_event() noexcept {
  if (const auto gd = game::active_gamedata()) {
    (void)gd->set_str(game::field::kReservedEvent, "");
    (void)gd->set_str(game::field::kReservedStarter.hash, "");
  }
}

// --- Nayru's Love --------------------------------------------------------------------------------

// Its time left lives in the player component, which a fast load never rebuilds, and a frame
// copies it over the GameData mirror the deserializer just restored: so it's put back here.
uptr player_component() noexcept {
  const uptr link = link_actor();
  const uptr comps = link ? ptr(link + game::off::kActorComponents) : 0;
  const uptr c = comps ? ptr(comps + game::off::kCompPlayer) : 0;
  return c && mapped(c + kNayruLeft, 12, true) ? c : 0;
}

bool nayru_get(f32& left, f32& total) noexcept {
  const uptr c = player_component();
  if (!c)
    return false;
  left = mem().read<f32>(c + kNayruLeft).value_or(0);
  total = mem().read<f32>(c + kNayruTotal).value_or(0);
  if (!(left > kNayruEps))
    left = total = 0;
  return true;
}

void restore_nayru(const MemfileSlot& st, usize slot_idx) noexcept {
  const auto& env = game::active_env();
  const uptr c = st.have_nayru ? player_component() : 0;
  if (!c)
    return;
  const bool on = mem().read<f32>(c + kNayruLeft).value_or(0) > kNayruEps;
  if (st.nayru_left > kNayruEps) {
    if (!on)
      platform::log_printf("memfile %d load: Nayru's Love on, %d frames left", static_cast<int>(slot_idx + 1),
                           static_cast<int>(st.nayru_left));
    (void)mem().write<f32>(c + kNayruLeft, st.nayru_left);
    (void)mem().write<f32>(c + kNayruTotal, st.nayru_total);
    (void)mem().write<f32>(c + kNayruMark, -1.0f);
  } else if (on) {
    platform::log_printf("memfile %d load: Nayru's Love off", static_cast<int>(slot_idx + 1));
    if (env.build->player_nayru_reset) {
      game::call_game<void(uptr)>(env.main_base, env.build->player_nayru_reset, c);
    } else {
      (void)mem().write<f32>(c + kNayruLeft, 0.0f);
      (void)mem().write<f32>(c + kNayruTotal, 0.0f);
      (void)mem().write<f32>(c + kNayruMark, -1.0f);
    }
  }
}

void restore_vitals_and_gear(const MemfileSlot& st, usize slot_idx) noexcept {
  const int n = static_cast<int>(slot_idx + 1);
  const auto now = game::world_time_seconds();
  if (st.have_time && world_manager() && game::set_world_time_seconds(st.time_sec % kDaySeconds)) {
    platform::log_printf("memfile %d load: time %02u:%02u -> %02u:%02u", n, now ? *now / 3600u : 99u,
                         now ? *now / 60u % 60u : 99u, st.time_sec / 3600u, st.time_sec / 60u % 60u);
  }
  if (const auto hp = game::link_health(); st.have_life && hp) {
    const auto cur = hp->cur.read();
    const auto max = hp->max.read();
    if (cur && max && *cur != st.life) {
      platform::log_printf("memfile %d load: life %d -> %d", n, static_cast<int>(*cur), static_cast<int>(st.life));
      (void)hp->cur.write(st.life <= *max ? st.life : *max);
    }
  }
  if (const auto gd = game::active_gamedata(); st.have_magic && gd) {
    if (const auto magic = gd->get_int(kFMagic); magic && *magic != st.magic) {
      platform::log_printf("memfile %d load: magic %d -> %d", n, static_cast<int>(*magic), static_cast<int>(st.magic));
      (void)gd->poke_int(kFMagic, st.magic);
      gd->set_int(kFMagic, st.magic);
    }
  }
  if (game::gear_reapply_now())
    platform::log_printf("memfile %d load: gear put on", n);
  restore_nayru(st, slot_idx);
}

// --- scene components ----------------------------------------------------------------------------

uptr scene_component(u32 index) noexcept {
  const auto& env = game::active_env();
  const auto comps = game::scene_components(env);
  return comps && comps->count > index ? comps->at(env, index) : 0;
}

uptr find_autosave_mgr() noexcept {
  const auto& env = game::active_env();
  if (!env.build->vt_autosave)
    return 0;
  const uptr m = scene_component(kSceneAutoSave);
  if (!m || (m & 7u) || !mapped(m, kAutoSaveSlotA + kSavePosSlotBytes, true))
    return 0;
  return ptr(m) == env.main_base + env.build->vt_autosave ? m : 0;
}

bool player_and_base_components(uptr& player_out, uptr& base_out) noexcept {
  const uptr link = link_actor();
  const uptr comps = link ? ptr(link + game::off::kActorComponents) : 0;
  const uptr player = comps ? ptr(comps + game::off::kCompPlayer) : 0;
  const uptr base = comps ? ptr(comps + game::off::kCompBase) : 0;
  if (!player || !base || (player & 7u) || (base & 7u) || !mapped(player, 0x1914, true) ||
      !mapped(base, 0x18A4, true) || ptr(player + 0x18) != link || ptr(base + 0x1340) != link) {
    return false;
  }
  player_out = player;
  base_out = base;
  return true;
}

uptr probe_component() noexcept {
  const uptr link = link_actor();
  const uptr comps = link ? ptr(link + game::off::kActorComponents) : 0;
  const uptr probe = comps ? ptr(comps + game::off::kCompProbe) : 0;
  return probe && !(probe & 7u) && mapped(probe, kProbeMapSize, true) ? probe : 0;
}

bool near_saved_pos(const MemfileSlot& st) noexcept {
  const auto p = st.have_pos ? link_pos() : std::nullopt;
  if (!p)
    return false;
  const f64 dx = p->x - st.x, dy = p->y - st.y, dz = p->z - st.z;
  return dx * dx + dy * dy + dz * dz <= 4.0;
}

void clear_far_flag() noexcept {
  uptr player = 0, base = 0;
  if (player_and_base_components(player, base)) {
    if (const auto f = mem().read<u32>(player + kPlayerGndFlags))
      (void)mem().write<u32>(player + kPlayerGndFlags, *f & ~kPlayerGndFar);
  }
}

void probe_reset_records(uptr probe) noexcept {
  static constexpr std::array<u8, kProbeCRecBytes> kZero{};
  (void)mem().write_bytes(probe + kProbeCRecords, kZero);
  (void)mem().write<i32>(probe + kProbeCMaxLevel, -1);
}

// Clears Probe C's held anchor: with has_point 0 the game runs all 64 rays on its next tick.
void clear_void_ring() noexcept {
  if (const uptr probe = probe_component()) {
    probe_reset_records(probe);
    (void)mem().write<u8>(probe + kProbeCHit, 0);
    (void)mem().write<u32>(probe + kProbeCExtraFlg, 0);
    (void)mem().write<i32>(probe + kProbeCExtraCnt, -1);
    (void)mem().write<u32>(probe + kProbeCDist3, kProbeFltMax);
    (void)mem().write<u32>(probe + kProbeCDist2, kProbeFltMax);
    (void)mem().write<u32>(probe + kProbeCPhase, 0);
  }
  clear_far_flag();
}

// Probe C's saved 8-unit fence, without its vtable or heap pointers; a file without one gets a
// fresh scan.
void restore_void_ring(const MemfileSlot& st) noexcept {
  if (!st.have_void_ring) {
    clear_void_ring();
    return;
  }
  const uptr probe = probe_component();
  if (!probe)
    return;
  probe_reset_records(probe);
  (void)mem().write<u32>(probe + kProbeCExtraFlg, 0);
  (void)mem().write<i32>(probe + kProbeCExtraCnt, -1);
  if (st.void_ring_hit && finite_vec3(st.void_ring_point)) {
    (void)write_pod(mem(), probe + kProbeCOrigin, st.void_ring_origin);
    (void)write_pod(mem(), probe + kProbeCPoint, st.void_ring_point);
    (void)write_pod(mem(), probe + kProbeCCell, st.void_ring_cell);
    (void)mem().write<i32>(probe + kProbeCFace, st.void_ring_face);
    (void)mem().write<u8>(probe + kProbeCHit, 1);
    (void)mem().write<u32>(probe + kProbeCPhase, st.void_ring_phase % 10u);
    std::array<f32, 3> q{};
    if (!st.have_pos || near_saved_pos(st))
      (void)read_pod(mem(), probe + kProbePos, q);
    else
      q = {static_cast<f32>(st.x), static_cast<f32>(st.y) + kProbeDefaultDy, static_cast<f32>(st.z)};
    const f32 dx = q[0] - st.void_ring_point[0];
    const f32 dy = q[1] - st.void_ring_point[1];
    const f32 dz = q[2] - st.void_ring_point[2];
    const f32 d2_sq = dx * dx + dz * dz;
    const f32 d3_sq = d2_sq + dy * dy;
    (void)mem().write<f32>(probe + kProbeCDist3, fast_sqrtf(d3_sq));
    (void)mem().write<f32>(probe + kProbeCDist2, fast_sqrtf(d2_sq));
  } else {
    (void)mem().write<u8>(probe + kProbeCHit, 0);
    (void)mem().write<u32>(probe + kProbeCDist3, kProbeFltMax);
    (void)mem().write<u32>(probe + kProbeCDist2, kProbeFltMax);
    (void)mem().write<u32>(probe + kProbeCPhase, 0);
  }
  clear_far_flag();
}

void sync_void_ring_during_load(const MemfileSlot& st, bool on_move_start) noexcept {
  if (st.have_void_ring) {
    if (near_saved_pos(st))
      restore_void_ring(st);
    else if (on_move_start)
      clear_void_ring();
  } else if (on_move_start) {
    clear_void_ring();
  }
}

// sead::GlobalRandom's xorshift128 state, through its holder.
uptr global_random() noexcept {
  const auto& env = game::active_env();
  if (!env.build->global_random_ptr)
    return 0;
  const uptr holder = ptr(env.main_base + env.build->global_random_ptr);
  const uptr rng = holder ? ptr(holder) : 0;
  return rng && !(rng & 3u) && mapped(rng, 16, true) ? rng : 0;
}

// Slot 6 of the vtable at `vt` when it is main's code (a component's "GameData changed"), or 0.
uptr gd_changed_fn(uptr vt) noexcept {
  const auto& env = game::active_env();
  const uptr slot6 = ptr(vt + 6 * 8);
  return slot6 >= env.main_base && slot6 < env.main_base + kMainCodeSize ? slot6 : 0;
}

void call_gd_changed(uptr fn, uptr m) noexcept {
  static constexpr std::array<u8, 0x20> kEverything{};  // no change bits: everything
  reinterpret_cast<void (*)(uptr, const void*)>(fn)(m, kEverything.data());
}

void resync_scene_gd_component(u32 idx, u32 vt_off, const char* label) noexcept {
  const auto& env = game::active_env();
  if (!vt_off)
    return;
  const uptr m = scene_component(idx);
  const uptr vt = env.main_base + vt_off;
  if (!m || (m & 7u) || !mapped(m, 8) || ptr(m) != vt)
    return;
  const uptr fn = gd_changed_fn(vt);
  if (!fn)
    return;
  call_gd_changed(fn, m);
  platform::log_printf("memfiles: %s resynced from GameData", label);
}

void resync_scene_mgrs() noexcept {
  const auto& env = game::active_env();
  resync_scene_gd_component(kSceneTimer, env.build->vt_timer_mgr, "TimerMgr");
  resync_scene_gd_component(kSceneMinigame, env.build->vt_minigame_mgr, "MinigameMgr");
}

void capture_link_extra(MemfileSlot& st) noexcept {
  const uptr link = link_actor();
  if (link) {
    if (const auto v = game::cct_velocity(link)) {
      st.vel = *v;
      st.have_vel = true;
    }
  }
  uptr player = 0, base = 0;
  if (player_and_base_components(player, base)) {
    const std::array<uptr, 6> at = {player + kPlayerFallOrig, player + kPlayerFallPeak, player + kPlayerJsHeight,
                                    player + kPlayerFallDist, base + kBaseFallOrig,     base + kBaseFallDist};
    for (usize i = 0; i < at.size(); i++)
      st.fall[i] = mem().read<f32>(at[i]).value_or(0.0f);
    st.have_fall = true;
    st.have_restart = mem().read_bytes(player + kPlayerRestart, st.player_restart).has_value();
  }
  if (const uptr autosave = find_autosave_mgr()) {
    (void)mem().read_bytes(autosave + kAutoSaveSlotA, st.savepos_a);
    (void)mem().read_bytes(autosave + kAutoSaveSlotB, st.savepos_b);
    st.have_savepos = true;
  }
  if (const uptr rng = global_random()) {
    (void)read_pod(mem(), rng, st.rng);
    st.have_rng = (st.rng[0] | st.rng[1] | st.rng[2] | st.rng[3]) != 0;
  }
  if (const uptr probe = probe_component()) {
    st.void_ring_hit = mem().read<u8>(probe + kProbeCHit).value_or(0) & 1u;
    (void)read_pod(mem(), probe + kProbeCPoint, st.void_ring_point);
    (void)read_pod(mem(), probe + kProbeCOrigin, st.void_ring_origin);
    (void)read_pod(mem(), probe + kProbeCCell, st.void_ring_cell);
    st.void_ring_face = mem().read<i32>(probe + kProbeCFace).value_or(0);
    st.void_ring_phase = mem().read<u32>(probe + kProbeCPhase).value_or(0) % 10u;
    st.have_void_ring =
        !st.void_ring_hit || (finite_vec3(st.void_ring_point) && finite_vec3(st.void_ring_origin));
  }
}

// A WarpMgr as its constructor leaves it: its vtable, and a listener's vtable at +0xB8.
bool is_warp_mgr(uptr m, uptr vt) noexcept {
  const auto& env = game::active_env();
  if (!mapped(m, 0xD0, true) || ptr(m) != vt)
    return false;
  const uptr listener = ptr(m + 0xB8);
  return listener >= env.main_base && listener < env.main_base + 0x5000000u;
}

// WarpMgr places Farore's Wind's sparkle only when told GameData changed, which the deserializer
// doesn't do, and ResetGimmick keeps the sparkle: so it's told after a fast load.
void refresh_warp_mgr(const MemfileSlot& st) noexcept {
  const auto& env = game::active_env();
  const uptr vt = env.build->vt_warp_mgr ? env.main_base + env.build->vt_warp_mgr : 0;
  const uptr m = vt ? scene_component(kSceneWarpMgr) : 0;
  if (!m || (m & 7u) || !is_warp_mgr(m, vt)) {
    platform::log_printf("memfiles: WarpMgr not found: Farore's Wind sparkle not refreshed");
    return;
  }
  const uptr fn = gd_changed_fn(vt);
  if (!fn)
    return;
  call_gd_changed(fn, m);
  const auto gd = game::active_gamedata();
  const auto banc = gd ? gd->get_str(kFFwBanc) : std::nullopt;
  const auto pos = gd ? gd->get_vec3(kFFwPos) : std::nullopt;
  if (banc && !st.map.empty() && *banc == st.map.view() && pos && env.build->warp_mgr_place) {
    game::call_game<void(uptr, f32, f32, f32)>(env.main_base, env.build->warp_mgr_place, m, pos->x, pos->y, pos->z);
    platform::log_printf("memfiles: Farore's Wind sparkle put at %.2f %.2f %.2f", static_cast<f64>(pos->x),
                         static_cast<f64>(pos->y), static_cast<f64>(pos->z));
  } else {
    platform::log_printf("memfiles: Farore's Wind sparkle re-read (no point on this map)");
  }
}

// Points Main.module's ResetGimmick transition at the root if the file is at `f`; true when `f`
// is Main.module.
bool patch_main_ainb(uptr f) noexcept {
  std::array<u8, kMainAinbHead.size()> head{};
  if (!mapped(f, kMainAinbSize, true) || !mem().read_bytes(f, head) || head != kMainAinbHead)
    return false;
  std::array<u8, 12> plug{};
  if (!mem().read_bytes(f + kMainAinbResetTo, plug))
    return false;
  if (!bytes_equal(plug.data() + 4, kMainAinbResetPlug.data() + 4, 8) || (plug[0] != 15 && plug[0] != 23) ||
      plug[1] || plug[2] || plug[3]) {
    return false;
  }
  if (plug[0] != 23) {
    (void)mem().write<u8>(f + kMainAinbResetTo, 23);
    platform::log_printf("memfiles: Main.module at %lx: ResetGimmick now returns to the root",
                         static_cast<unsigned long>(f));
  }
  return true;
}

// Sequence/Main.module.ainb runs, side by side from its root (node 23), what opens the item wheel
// and the picker of its branches (node 15). The ResetGimmick branch ends with a transition to node
// 15 alone, which leaves the item wheel dead until something leaves Main: before each fast load,
// point it at node 23 as the map change branch does. Chain: Sequence (scene component 0) [+0xE8]
// controller holders, a holder's controller at +0x18, its AINB files (count +0x168, array +0x170),
// each holding the file's bytes at +0x10.
void patch_main_module() noexcept {
  const uptr sequence = scene_component(kSceneSequence);
  const uptr holders = sequence ? ptr(sequence + kSeqHolders) : 0;
  const auto n_holders = holders ? to_optional(mem().read<u32>(holders)) : std::nullopt;
  if (n_holders && *n_holders <= kSeqHoldersMax) {
    const uptr holder_list = ptr(holders + 8);
    for (u32 i = 0; holder_list && i < *n_holders; i++) {
      const uptr holder = ptr(holder_list + i * sizeof(uptr));
      const uptr ctrl = holder ? ptr(holder + kHolderController) : 0;
      const auto n_defs = ctrl ? to_optional(mem().read<u32>(ctrl + kCtrlDefCount)) : std::nullopt;
      if (!n_defs || *n_defs > kCtrlDefsMax)
        continue;
      const uptr defs = ptr(ctrl + kCtrlDefs);
      for (u32 k = 0; defs && k < *n_defs; k++) {
        const uptr def = ptr(defs + k * sizeof(uptr));
        if (def && patch_main_ainb(ptr(def + kDefFile)))
          return;
      }
    }
  }
  platform::log_printf("memfiles: Main.module not found: no item wheel after this fast load");
}

void reset_preactor_flags() noexcept {
  const auto& env = game::active_env();
  if (!env.build->preactor_update_flags)
    return;
  u8 yes = 1;
  std::array<u64, 10> node{};
  for (usize i = 4; i <= 8; i++)
    node[i] = reinterpret_cast<u64>(&yes);
  game::call_game<void(void*)>(env.main_base, env.build->preactor_update_flags, node.data());
}

// The game's pause screen or map is up or opening (the item wheel, which pauses with no menu
// screen, isn't).
bool pause_menu_up() noexcept {
  const auto gd = game::active_gamedata();
  if (!gd)
    return false;
  const bool pausing = gd->get_bool(kFPrePause).value_or(false) || gd->get_int(kFPrePauseRequests).value_or(0) > 0;
  return pausing || (gd->game_paused() && gd->game_menu_screen());
}

bool gd_flag(u32 hash) noexcept {
  const auto gd = game::active_gamedata();
  return gd && gd->get_bool(hash).value_or(false);
}

// Whether `n` bytes would fit in the pool once `reclaim`'s buffers are freed.
bool pool_would_fit_reclaiming(usize n, const MemfileSlot& reclaim) noexcept {
  const std::array<const void*, 8> bufs = {
      reclaim.save_buf.data(), reclaim.s_scalars.data(), reclaim.s_strs.data(),       reclaim.actors.data(),
      reclaim.actor_bb.data(), reclaim.cuccos.data(),    reclaim.held.actor_bb.data(), reclaim.held.ai_bb.data()};
  return g_memfile_pool.would_fit(n, [&](const void* p) noexcept {
    return std::ranges::contains(bufs, p);
  });
}

void long_log(const char* fmt, ...) noexcept __attribute__((format(printf, 1, 2)));
void long_log(const char* fmt, ...) noexcept {
  std::array<char, 320> buf{};
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf.data(), buf.size(), fmt, ap);
  va_end(ap);
  platform::log_printf("%s", buf.data());
}

std::string_view active_game_version() noexcept {
  const auto& env = game::active_env();
  return (env.valid() && env.build) ? env.build->version : std::string_view{"1.0.0"};
}

}  // namespace

// --- shared with the held-actor phase ------------------------------------------------------------

void memfile_set_core_hooks(const MemfileCoreHooks* hooks) noexcept { g_hooks = hooks; }

// At least 2 frames after the teleport so physics ticks once, within 0.25 on every axis, and the
// saved facing (dropped after 12 frames in case a slope or wall turns him).
bool memfile_link_at(const MemfileSlot& st, i32 frames) noexcept {
  if (frames < 2)
    return false;
  const auto p = link_pos();
  if (!p)
    return false;
  if (p->x - st.x >= 0.25 || st.x - p->x >= 0.25 || p->y - st.y >= 0.25 || st.y - p->y >= 0.25 ||
      p->z - st.z >= 0.25 || st.z - p->z >= 0.25) {
    return false;
  }
  if (st.fx * st.fx + st.fz * st.fz >= 0.25 && frames < 12) {
    const auto f = link_facing();
    if (!f || f->fx * st.fx + f->fz * st.fz < 0.98)
      return false;
  }
  return true;
}

bool memfile_move_link(const MemfileSlot& st) noexcept {
  const Vec3 to{static_cast<f32>(st.x), static_cast<f32>(st.y), static_cast<f32>(st.z)};
  if (st.fx * st.fx + st.fz * st.fz < 0.25)
    return teleport(to, nullptr);
  const f32 c = static_cast<f32>(st.fz), sn = static_cast<f32>(st.fx);
  const std::array<f32, 9> rotation = {c, 0, sn, 0, 1, 0, -sn, 0, c};
  return teleport(to, rotation.data());
}

void memfile_restore_link_extra(const MemfileSlot& st) noexcept {
  const uptr link = link_actor();
  uptr player = 0, base = 0;
  const bool have_pb = player_and_base_components(player, base);
  if (st.have_fall && have_pb) {
    const std::array<uptr, 6> at = {player + kPlayerFallOrig, player + kPlayerFallPeak, player + kPlayerJsHeight,
                                    player + kPlayerFallDist, base + kBaseFallOrig,     base + kBaseFallDist};
    for (usize i = 0; i < at.size(); i++)
      (void)mem().write<f32>(at[i], st.fall[i]);
  } else if (link) {
    (void)game::cct_clear_fall_distance(link);
  }
  if (st.have_restart && have_pb)
    (void)mem().write_bytes(player + kPlayerRestart, st.player_restart);
  if (const uptr autosave = st.have_savepos ? find_autosave_mgr() : 0) {
    (void)mem().write_bytes(autosave + kAutoSaveSlotA, st.savepos_a);
    (void)mem().write_bytes(autosave + kAutoSaveSlotB, st.savepos_b);
  }
  if (st.have_rng && (st.rng[0] | st.rng[1] | st.rng[2] | st.rng[3])) {
    if (const uptr rng = global_random())
      (void)write_pod(mem(), rng, st.rng);
  }
  restore_void_ring(st);
  if (st.have_vel && link)
    (void)game::cct_set_velocity(link, st.vel);
}

// --- the feature ---------------------------------------------------------------------------------

constinit MemfileFeature g_memfile{};
MemfileStore& MemfileFeature::store() noexcept { return g_memfile_store; }

MemfilePool& MemfileFeature::pool() noexcept { return g_memfile_pool; }

void MemfileFeature::set_phase(Phase p) noexcept {
  phase_ = p;
  phase_frames_ = 0;
  quiet_frames_ = 0;
}

void MemfileFeature::set_statusf(const char* fmt, usize idx) noexcept {
  std::array<char, 96> buf{};
  std::snprintf(buf.data(), buf.size(), app::lang_table().translate_fmt(fmt).data(),
                static_cast<int>(idx + 1));
  status_.assign(std::string_view(buf.data()));
}

void MemfileFeature::clear_slot(usize idx) noexcept {
  if (idx >= kMemfileSlots)
    return;
  store().slots[idx].clear();
}

void MemfileFeature::format_slot_text(usize idx, StringSink& out) const noexcept {
  if (idx >= kMemfileSlots)
    return;
  const auto& s = store().slots[idx];
  if (!s.occupied) {
    app::trf(out, "%d: empty", static_cast<int>(idx + 1));
    return;
  }
  out.cat(static_cast<i64>(idx + 1), ": ", s.map.view());
  if (s.is_child.has_value())
    out.cat(app::tr(*s.is_child ? " (child)" : " (adult)"));
}

void MemfileFeature::retire_inflight_buf() noexcept {
  if (!inflight_save_buf_)
    return;
  const uptr desc0 = gd_file0_desc(nullptr, nullptr);
  if (!desc0 || !(desc_u8(desc0, kGdDescFlags) & kGdFlagSaveWork) ||
      ptr(desc0 + kGdDescSaveBuf) != reinterpret_cast<uptr>(inflight_save_buf_.data())) {
    inflight_save_buf_.reset();
  }
}

// The load is over but its camera is still watched: a new save, load or import ends that.
void MemfileFeature::end_camera_guard() noexcept {
  if (phase_ == Phase::Camera && camera_guard_)
    set_phase(Phase::Idle);
}

// --- save ----------------------------------------------------------------------------------------

void MemfileFeature::save_fail(std::string_view notice) noexcept {
  platform::log_printf("memfile %d save: %.*s", static_cast<int>(load_slot_ + 1), static_cast<int>(notice.size()),
                       notice.data());
  render::post_notice(notice);
  auto& staging = store().staging;
  const uptr desc0 = gd_file0_desc(nullptr, nullptr);
  if (staging.save_buf && desc0 && (desc_u8(desc0, kGdDescFlags) & kGdFlagSaveWork) &&
      ptr(desc0 + kGdDescSaveBuf) == reinterpret_cast<uptr>(staging.save_buf.data())) {
    inflight_save_buf_ = std::move(staging.save_buf);
  }
  staging.clear();
  status_.clear();
  set_phase(Phase::Idle);
}

void MemfileFeature::finish_save(uptr desc0) noexcept {
  auto& staging = store().staging;
  auto& slot = store().slots[load_slot_];
  const u32 written = mem().read<u32>(desc0 + kGdDescWritten).value_or(0);
  const u32 magic = load_le<u32>(staging.save_buf.data());
  if (magic != kGdSaveMagic || written < 16u || written > staging.save_buf.size()) {
    save_fail("can't save a memfile: game data not readable");
    return;
  }
  const usize orig_cap = staging.save_buf.size();
  if (g_memfile_pool.owns(staging.save_buf.data())) {
    staging.save_buf.shrink(written);
  } else {
    // The save buffer fell back to main's heap: move the snapshot into the pool if it fits.
    auto packed = MemfileBuf::alloc(g_memfile_pool, written, false);
    if (!packed && slot.occupied && pool_would_fit_reclaiming(written, slot)) {
      slot.clear();
      packed = MemfileBuf::alloc(g_memfile_pool, written, false);
    }
    if (!packed && written + 4096u < orig_cap)
      packed = MemfileBuf::alloc(g_memfile_pool, written, true);
    if (packed) {
      std::memcpy(packed.data(), staging.save_buf.data(), written);
      staging.save_buf = std::move(packed);
    } else {
      staging.save_buf.shrink(written);
    }
  }
  staging.occupied = true;
  slot = std::move(staging);
  staging.clear();
  status_.clear();
  set_phase(Phase::Idle);
  const auto& st = slot;
  long_log("memfile %d saved: %s at \"%s\", %.2f %.2f %.2f facing %.3f,%.3f, life %d, magic %d, time %02u:%02u, "
           "%u/%u bytes binary (%u KiB pool free), %u scalars + %u strings session, %u actors%s%s%s",
           static_cast<int>(load_slot_ + 1), st.map.c_str(), st.start.c_str(), st.x, st.y, st.z, st.fx, st.fz,
           static_cast<int>(st.life), static_cast<int>(st.magic), st.have_time ? st.time_sec / 3600u : 99u,
           st.have_time ? st.time_sec / 60u % 60u : 99u, static_cast<unsigned>(written),
           static_cast<unsigned>(orig_cap), static_cast<unsigned>(g_memfile_pool.free_bytes() >> 10),
           static_cast<unsigned>(st.s_scalar_count), static_cast<unsigned>(st.s_str_count),
           static_cast<unsigned>(st.actor_count), st.actors_truncated ? " (capped)" : "",
           st.held.valid ? ", holding " : "", st.held.valid ? st.held.pack_name.data() : "");
  render::post_noticef("memfile %d saved", static_cast<int>(load_slot_ + 1));
}

bool MemfileFeature::save_slot(usize s) noexcept {
  if (s >= kMemfileSlots)
    return false;
  end_camera_guard();
  if (phase_ != Phase::Idle) {
    render::post_notice("memfile is busy");
    return false;
  }
  if (gd_flag(kFIsLoadingBanc) || warp_pending()) {
    render::post_notice("can't save a memfile while a map is loading");
    return false;
  }
  const bool game_over = gd_flag(kFIsGameOver);
  if (in_cutscene() || game_over) {
    render::post_notice(game_over ? "can't save a memfile during a game over"
                                  : "can't save a memfile during a cutscene");
    return false;
  }
  if (pause_menu_up()) {
    render::post_notice("can't save a memfile while the game is paused");
    return false;
  }
  retire_inflight_buf();
  if (inflight_save_buf_) {
    render::post_notice("memfile is busy");
    return false;
  }
  const auto& env = game::active_env();
  const auto gd = game::active_gamedata();
  uptr mgr = 0;
  u32 buf_size = 0;
  if (!env.valid() || !gd || !gd->ready() || !gd_file0_desc(&mgr, &buf_size) ||
      (!env.build->gd_request_save && !(g_hooks && g_hooks->request_save))) {
    render::post_notice("can't save a memfile: game data not found");
    return false;
  }
  const auto map = gd->get_str(game::field::kCurrentMap);
  if (!map || map->empty()) {
    render::post_notice("can't save a memfile: the map isn't known");
    return false;
  }

  auto& staging = store().staging;
  staging.clear();
  clear_post_load_jobs();
  // Small metadata first, so the save buffer sits at the pool's tail and its shrink frees one run.
  const Cap sess = capture_session(staging);
  if (sess != Cap::Ok) {
    staging.clear();
    render::post_notice(sess == Cap::BadGameData ? "can't save a memfile: game data not readable"
                                                 : "can't save a memfile: out of memory");
    return false;
  }
  if (!capture_actors(staging, g_memfile_pool) || !capture_held_actor(staging, g_memfile_pool)) {
    staging.clear();
    render::post_notice("can't save a memfile: out of memory");
    return false;
  }
  staging.save_buf = MemfileBuf::alloc(g_memfile_pool, buf_size);
  if (!staging.save_buf) {
    platform::log_printf("memfile %d save: out of memory for %u-byte save buffer (%u KiB pool free)",
                         static_cast<int>(s + 1), static_cast<unsigned>(buf_size),
                         static_cast<unsigned>(g_memfile_pool.free_bytes() >> 10));
    staging.clear();
    render::post_notice("can't save a memfile: out of memory");
    return false;
  }

  staging.map = *map;
  staging.start = gd->get_str(game::field::kReservedSpawn).value_or(FixedString<64>{});
  if (const auto p = link_pos()) {
    staging.have_pos = true;
    staging.x = p->x;
    staging.y = p->y;
    staging.z = p->z;
    if (const auto f = link_facing()) {
      staging.fx = f->fx;
      staging.fz = f->fz;
    }
  }
  if (const auto hp = game::link_health()) {
    if (const auto cur = hp->cur.read()) {
      staging.have_life = true;
      staging.life = *cur;
    }
  }
  if (const auto mp = gd->get_int(kFMagic)) {
    staging.have_magic = true;
    staging.magic = *mp;
  }
  staging.have_nayru = nayru_get(staging.nayru_left, staging.nayru_total);
  capture_link_extra(staging);
  if (const auto child = gd->get_bool(kFIsChildhood))
    staging.is_child = *child;
  if (const auto t = game::world_time_seconds()) {
    staging.have_time = true;
    staging.time_sec = *t;
  }
  memfile_camera_take(staging);
  capture_hookshots(staging);

  load_slot_ = s;
  world_hook(env.build->wm_on_save);
  set_statusf("saving memfile %d", s);
  if (request_gd_save(mgr, staging.save_buf.data()))
    set_phase(Phase::SavingWait);
  else
    set_phase(Phase::SavingReq);
  return true;
}

void MemfileFeature::step_saving(uptr mgr, uptr desc0) noexcept {
  if (phase_ == Phase::SavingReq) {
    if (!mgr || !desc0) {
      if (phase_frames_ > kSaveReqTimeout)
        save_fail("can't save a memfile: game data not readable");
      return;
    }
    if (request_gd_save(mgr, store().staging.save_buf.data()))
      set_phase(Phase::SavingWait);
    else if (phase_frames_ > kSaveReqTimeout)
      save_fail("can't save a memfile: autosave busy");
    return;
  }
  if (!mgr || !desc0) {
    if (phase_frames_ > kSaveWaitTimeout)
      save_fail("can't save a memfile: game data not readable");
    return;
  }
  const u8 flags = desc_u8(desc0, kGdDescFlags);
  const u8 busy = mem().read<u8>(mgr + kGdMgrSyncBusy).value_or(1);
  const i32 active = mem().read<i32>(mgr + kGdMgrActiveSaves).value_or(1);
  if (!(flags & (kGdFlagSaveReq | kGdFlagSaveWork)) && active <= 0 && !busy)
    finish_save(desc0);
  else if (phase_frames_ > kSaveWaitTimeout)
    save_fail("can't save a memfile: save timed out");
}

// --- load ----------------------------------------------------------------------------------------

void MemfileFeature::fail(std::string_view notice) noexcept {
  clear_overrides();
  clear_post_load_jobs();
  platform::log_printf("memfile %d load: %.*s", static_cast<int>(load_slot_ + 1), static_cast<int>(notice.size()),
                       notice.data());
  render::post_notice(notice);
  status_.clear();
  set_phase(Phase::Idle);
}

bool MemfileFeature::can_fast_reload(const MemfileSlot& st) const noexcept {
  if (!fast_reload_ || !st.is_child.has_value() || !link_actor())
    return false;
  const auto gd = game::active_gamedata();
  if (!gd)
    return false;
  const auto cur_map = gd->get_str(game::field::kCurrentMap);
  const auto cur_child = gd->get_bool(kFIsChildhood);
  if (!cur_map || *cur_map != st.map.view() || !cur_child || *cur_child != *st.is_child)
    return false;
  const bool game_over = gd->get_bool(kFIsGameOver).value_or(false);
  const auto hp = game::link_health();
  const auto cur_hp = hp ? to_optional(hp->cur.read()) : std::nullopt;
  const bool alive = !cur_hp || *cur_hp > 0;
  return !game_over && alive && gd->get_bool(kFReqResetGimmick).has_value();
}

bool MemfileFeature::start_load_now(usize s, uptr mgr) noexcept {
  clear_post_load_jobs();
  const auto& st = store().slots[s];
  load_slot_ = s;
  if (can_fast_reload(st)) {
    if (!request_gd_load(mgr, st.save_buf.data())) {
      render::post_notice("can't load a memfile now: game data is busy");
      return false;
    }
    platform::log_printf("memfile %d load (fast ResetGimmick): %s", static_cast<int>(s + 1), st.map.c_str());
    fast_load_ = true;
    set_statusf("loading memfile %d", s);
    set_phase(Phase::FastWaitGd);
    return true;
  }

  platform::log_printf("memfile %d load (full): %s at \"%s\"", static_cast<int>(s + 1), st.map.c_str(),
                       st.start.c_str());
  const bool asked = g_hooks && g_hooks->warp_silent
                         ? g_hooks->warp_silent(st.map.view(), st.start.view(), st.have_pos)
                         : age_feature().warp_to_silent(st.map.view(), st.start.view(), st.have_pos);
  if (!asked) {
    render::post_notice("can't load a memfile now: the game refused the map change");
    platform::log_printf("memfile %d load: refused before GameData touched", static_cast<int>(s + 1));
    return false;
  }
  old_actor_ = link_actor();
  saw_unload_ = false;
  overrides_armed_ = false;
  fast_load_ = false;
  set_statusf("loading memfile %d", s);
  set_phase(Phase::WaitLoading);
  return true;
}

bool MemfileFeature::load_slot(usize s) noexcept {
  if (s >= kMemfileSlots)
    return false;
  const auto& st = store().slots[s];
  if (!st.occupied || !st.save_buf) {
    render::post_notice("that memfile is empty");
    return false;
  }
  end_camera_guard();
  if (phase_ != Phase::Idle) {
    render::post_notice("memfile is busy");
    return false;
  }
  if (gd_flag(kFIsLoadingBanc) || warp_pending()) {
    render::post_notice("a map is already loading");
    return false;
  }
  if (pause_menu_up()) {
    render::post_notice("can't load a memfile while the game is paused");
    return false;
  }
  const auto& env = game::active_env();
  const auto gd = game::active_gamedata();
  uptr mgr = 0;
  u32 buf_size = 0;
  if (!env.valid() || !gd || !gd->ready() || !gd_file0_desc(&mgr, &buf_size) ||
      (!env.build->gd_request_load && !(g_hooks && g_hooks->request_load)) || buf_size < st.save_buf.size()) {
    render::post_notice("can't load that memfile: game data not found");
    return false;
  }
  if (in_cutscene()) {
    const bool skipped =
        g_hooks && g_hooks->eventskip_start ? g_hooks->eventskip_start() : eventskip_feature().skip_now();
    if (!skipped) {
      render::post_notice("can't load a memfile during a cutscene");
      return false;
    }
    platform::log_printf("memfile %d load: ending cutscene before loading", static_cast<int>(s + 1));
    load_slot_ = s;
    set_statusf("loading memfile %d", s);
    set_phase(Phase::CancelEvent);
    return true;
  }
  return start_load_now(s, mgr);
}

void MemfileFeature::trigger_reset_gimmick() noexcept {
  drop_link_held_actor();
  delete_spawned_held_actors();
  reset_preactor_flags();
  if (const auto gd = game::active_gamedata()) {
    (void)gd->poke_int(kFResetGimmickOpt, 0);
    gd->set_int(kFResetGimmickOpt, 0);
    patch_main_module();
    (void)gd->set_bool(kFReqResetGimmick, true);
  }
  saw_reset_req_ = false;
  reset_unpaused_frames_ = 0;
  set_phase(Phase::FastWaitReset);
}

void MemfileFeature::step_fast_load(const MemfileSlot& st, uptr desc0) noexcept {
  switch (phase_) {
    case Phase::FastWaitGd:
      if (!desc0) {
        fail("memfile load: game data not readable");
        return;
      }
      if (desc_u8(desc0, kGdDescFlags) & kGdFlagLoadReq) {
        if (phase_frames_ > kGdLoadTimeout)
          fail("memfile load: game data timed out");
        return;
      }
      if (!desc_u8(desc0, kGdDescLoadOk)) {
        fail("memfile load: game data rejected");
        return;
      }
      (void)restore_session(st, load_slot_);
      world_hook(game::active_env().build->wm_on_load);
      navi_on_load();
      quests_resync();
      resync_scene_mgrs();
      restore_vitals_and_gear(st, load_slot_);
      if (st.have_pos && memfile_move_link(st)) {
        sync_void_ring_during_load(st, true);
        set_statusf("loading memfile %d: placing Link", load_slot_);
        set_phase(Phase::FastMovePre);
      } else {
        trigger_reset_gimmick();
      }
      break;
    case Phase::FastMovePre:
      if (st.have_void_ring)
        sync_void_ring_during_load(st, false);
      if (memfile_link_at(st, phase_frames_) || phase_frames_ >= kFastMoveTimeout)
        trigger_reset_gimmick();
      else if (phase_frames_ % kFastMoveRetry == 0)
        (void)memfile_move_link(st);
      break;
    case Phase::FastWaitReset: {
      if (st.have_void_ring && near_saved_pos(st))
        restore_void_ring(st);
      const auto gd = game::active_gamedata();
      if (!gd || !gd->game_paused())
        reset_unpaused_frames_++;
      const bool req = gd && gd->get_bool(kFReqResetGimmick).value_or(false);
      if (req)
        saw_reset_req_ = true;
      if ((phase_frames_ >= 2 || saw_reset_req_) && !req) {
        clear_overrides();
        restore_vitals_and_gear(st, load_slot_);
        begin_move_or_camera(st);
      } else if (reset_unpaused_frames_ > kResetTimeout) {
        clear_overrides();
        platform::log_printf("memfile %d load: ResetGimmick timed out", static_cast<int>(load_slot_ + 1));
        restore_vitals_and_gear(st, load_slot_);
        begin_move_or_camera(st);
      }
      break;
    }
    default:
      break;
  }
}

void MemfileFeature::step_full_load(const MemfileSlot& st, uptr mgr, uptr desc0, bool loading) noexcept {
  switch (phase_) {
    case Phase::WaitLoading:
      if (!warp_requested()) {
        fail("memfile load: the map didn't reload");
        return;
      }
      if (!overrides_armed_ && !warp_pending()) {
        arm_load_overrides(st);
        clear_boot_event();
        overrides_armed_ = true;
      }
      if (loading || link_actor() != old_actor_) {
        if (!overrides_armed_) {
          arm_load_overrides(st);
          overrides_armed_ = true;
        }
        clear_boot_event();
        if (!mgr || !desc0 || !request_gd_load(mgr, st.save_buf.data())) {
          fail("memfile load: game data load failed");
          return;
        }
        set_phase(Phase::FullWaitGd);
      } else if (warp_abandoned() || phase_frames_ > kLoadStartTimeout) {
        if (warp_pending())
          warp_feature().cancel();
        fail("memfile load: the map didn't reload");
      }
      break;
    case Phase::FullWaitGd:
      if (!desc0) {
        fail("memfile load: game data not readable");
        return;
      }
      if (desc_u8(desc0, kGdDescFlags) & kGdFlagLoadReq) {
        if (phase_frames_ > kGdLoadTimeout)
          fail("memfile load: game data timed out");
        return;
      }
      if (!desc_u8(desc0, kGdDescLoadOk)) {
        fail("memfile load: game data rejected");
        return;
      }
      (void)restore_session(st, load_slot_);
      world_hook(game::active_env().build->wm_on_load);
      if (st.have_time && world_manager())
        (void)game::set_world_time_seconds(st.time_sec % kDaySeconds);
      navi_on_load();
      quests_resync();
      resync_scene_mgrs();
      set_phase(Phase::WaitArrival);
      break;
    case Phase::WaitArrival: {
      const auto gd = game::active_gamedata();
      const auto map = gd ? gd->get_str(game::field::kCurrentMap) : std::nullopt;
      const uptr link = link_actor();
      if (!loading && map && *map == st.map.view() && link && (link != old_actor_ || saw_unload_)) {
        clear_overrides();
        if (st.have_void_ring && near_saved_pos(st))
          restore_void_ring(st);
        set_statusf("loading memfile %d: placing Link", load_slot_);
        set_phase(Phase::WaitSettle);
      } else if (phase_frames_ > kArrivalTimeout) {
        fail("memfile load: the map didn't finish loading");
      }
      break;
    }
    case Phase::WaitSettle:
      if (loading || !link_actor()) {
        quiet_frames_ = 0;
        break;
      }
      if (st.have_void_ring && near_saved_pos(st))
        restore_void_ring(st);
      quiet_frames_ = in_cutscene() ? 0 : quiet_frames_ + 1;
      if (quiet_frames_ >= kQuietFrames || phase_frames_ > kSettleTimeout) {
        if (quiet_frames_ < kQuietFrames)
          platform::log_printf("memfile %d load: an event still runs, moving Link anyway",
                               static_cast<int>(load_slot_ + 1));
        restore_vitals_and_gear(st, load_slot_);
        begin_move_or_camera(st);
      }
      break;
    default:
      break;
  }
}

void MemfileFeature::finish_load() noexcept {
  if (fast_load_)
    refresh_warp_mgr(store().slots[load_slot_]);
  render::post_notice("memfile loaded");
  status_.clear();
  set_phase(Phase::Idle);
}

void MemfileFeature::begin_camera_or_finish(const MemfileSlot& st) noexcept {
  if (st.have_camera) {
    camera_frames_ = camera_guard_ = 0;
    set_phase(Phase::Camera);
  } else {
    finish_load();
  }
}

void MemfileFeature::begin_hookshot_or_camera(const MemfileSlot& st) noexcept {
  if (begin_hookshot_restore(st))
    set_phase(Phase::Hookshot);
  else
    begin_camera_or_finish(st);
}

void MemfileFeature::begin_held_or_camera(const MemfileSlot& st) noexcept {
  if (held_restore_possible(st)) {
    begin_held_restore();
    set_phase(Phase::Held);
  } else {
    begin_hookshot_or_camera(st);
  }
}

void MemfileFeature::begin_actors_or_camera(const MemfileSlot& st) noexcept {
  const auto& env = game::active_env();
  if (st.have_actors && env.valid() && env.build->actor_mgr_ptr)
    set_phase(Phase::Actors);
  else
    begin_held_or_camera(st);
}

void MemfileFeature::begin_move_or_camera(const MemfileSlot& st) noexcept {
  if (st.have_pos && memfile_move_link(st)) {
    sync_void_ring_during_load(st, true);
    set_phase(Phase::Moving);
  } else if (st.have_pos) {
    platform::log_printf("memfile %d load: Link couldn't be moved to its position", static_cast<int>(load_slot_ + 1));
    render::post_notice("memfile loaded, but Link couldn't be moved to its position");
    status_.clear();
    set_phase(Phase::Idle);
  } else {
    if (!st.have_camera && !st.have_actors)
      platform::log_printf("memfile %d loaded (no position)", static_cast<int>(load_slot_ + 1));
    begin_actors_or_camera(st);
  }
}

void MemfileFeature::step_post_move(const MemfileSlot& st) noexcept {
  const int n = static_cast<int>(load_slot_ + 1);
  if (phase_ == Phase::Moving) {
    if (memfile_link_at(st, phase_frames_)) {
      memfile_restore_link_extra(st);
      const auto f = link_facing().value_or(game::LinkFacing{});
      platform::log_printf("memfile %d loaded (Link placed after %d frames, facing %.3f,%.3f, saved %.3f,%.3f)", n,
                           phase_frames_, f.fx, f.fz, st.fx, st.fz);
      begin_actors_or_camera(st);
    } else if (phase_frames_ > kMoveTimeout) {
      fail("memfile loaded, but Link couldn't be moved to its position");
    } else {
      if (st.have_void_ring)
        sync_void_ring_during_load(st, false);
      if (phase_frames_ % kMoveRetryEvery == 0)
        (void)memfile_move_link(st);
    }
    return;
  }

  if (phase_ == Phase::Actors) {
    if (st.held.valid && st.have_pos && !memfile_link_at(st, 0))
      (void)memfile_move_link(st);
    restore_actors_pass(st, load_slot_, phase_frames_ == 1, phase_frames_ >= kActorRestoreFrames);
    if (phase_frames_ >= kActorRestoreFrames)
      begin_held_or_camera(st);
    return;
  }

  if (phase_ == Phase::Held) {
    if (step_held_restore(st, load_slot_, phase_frames_))
      begin_hookshot_or_camera(st);
    return;
  }

  if (phase_ == Phase::Hookshot) {
    if (step_hookshot_restore(st, load_slot_, phase_frames_, fast_load_))
      begin_camera_or_finish(st);
    return;
  }

  const bool log_why = phase_frames_ == 1;
  memfile_camera_log_why(log_why);
  f32 off = 0;
  if (camera_guard_) {
    // A full reload: the new map can turn the camera back to its default after the restore.
    camera_guard_++;
    if (memfile_camera_angle_off(st, off) && off > kCameraTurned && camera_reapplies_ < kCameraReapplies) {
      camera_reapplies_++;
      platform::log_printf("memfile %d load: camera turned away %d frames after the restore (%.1f degrees), "
                           "put back again",
                           n, camera_guard_, static_cast<f64>(off));
      camera_guard_ = 0;
      camera_frames_ = 1;  // the writes again, the actions found afresh
    } else if (camera_guard_ > kCameraGuard) {
      platform::log_printf("memfile %d load: camera held (%d re-applies, %.1f degrees off)", n, camera_reapplies_,
                           static_cast<f64>(off));
      set_phase(Phase::Idle);
      return;
    } else {
      return;
    }
  } else if (!camera_frames_) {
    camera_reapplies_ = 0;
    if (fast_load_) {
      camera_frames_ = 1;  // in place: the drawn camera stays the player camera
    } else if (memfile_camera_drawn()) {
      platform::log_printf("memfile %d load: the player camera is drawn after %d frames", n, phase_frames_);
      camera_frames_ = 1;
    } else if (phase_frames_ > kCameraWait) {
      platform::log_printf("memfile %d load: the player camera wasn't drawn within %d frames, put back anyway", n,
                           kCameraWait);
      camera_frames_ = 1;
    } else {
      if (log_why)
        memfile_camera_probe();
      return;
    }
  } else {
    camera_frames_++;
  }
  if (camera_frames_ == 1 && fast_load_) {
    const bool arrived = memfile_camera_arrive();
    platform::log_printf("memfile %d load: camera target %s", n,
                         arrived ? "reset as on arrival" : "not reset (follow target not found)");
  }
  if (camera_frames_ == 1) {
    std::array<f32, 6> v{};
    if (memfile_camera_view(v))
      camera_last_at_ = {v[3], v[4], v[5]};
  }
  // The saved angle, written every frame until the look-at has settled.
  if (st.have_component)
    memfile_camera_put_component(st);
  memfile_camera_put_actions(st, camera_frames_ == 1);
  if (!memfile_camera_put(st))
    platform::log_printf("memfile %d load: the player camera wasn't found", n);
  f32 gap = 0, moved = 0;
  const bool seen = memfile_camera_at_gap(st.view.data() + 3, camera_last_at_, gap, moved);
  const bool settled = !seen || gap <= kCameraNear || (camera_frames_ > 1 && moved <= kCameraStill);
  if ((camera_frames_ >= kCameraWriteFrames && settled) || camera_frames_ >= kCameraSettleMax) {
    std::array<f32, 6> v{};
    if (memfile_camera_view(v)) {
      long_log("memfile %d loaded: camera eye %.2f %.2f %.2f at %.2f %.2f %.2f (saved %.2f %.2f %.2f at %.2f %.2f "
               "%.2f), %d frames, look-at %.3f off%s",
               n, static_cast<f64>(v[0]), static_cast<f64>(v[1]), static_cast<f64>(v[2]), static_cast<f64>(v[3]),
               static_cast<f64>(v[4]), static_cast<f64>(v[5]), static_cast<f64>(st.view[0]),
               static_cast<f64>(st.view[1]), static_cast<f64>(st.view[2]), static_cast<f64>(st.view[3]),
               static_cast<f64>(st.view[4]), static_cast<f64>(st.view[5]), camera_frames_, static_cast<f64>(gap),
               settled ? "" : " (still moving)");
    }
    if (fast_load_) {
      finish_load();
    } else {
      if (!camera_reapplies_) {
        render::post_notice("memfile loaded");  // watched a while longer, quietly
        status_.clear();
      }
      camera_guard_ = 1;
    }
  }
}

void MemfileFeature::handle_binds() noexcept {
  auto& binds = app::binds();
  if (binds.triggered(app::Command::MemfileSave)) {
    (void)save_slot(active_slot_);
  } else if (binds.triggered(app::Command::MemfileLoad)) {
    (void)load_slot(active_slot_);
  } else if (binds.triggered(app::Command::MemfileNext) || binds.triggered(app::Command::MemfilePrev)) {
    const usize step = binds.triggered(app::Command::MemfileNext) ? 1 : kMemfileSlots - 1;
    active_slot_ = (active_slot_ + step) % kMemfileSlots;
    std::array<char, 64> sbuf{};
    StringSink ss(sbuf);
    format_slot_text(active_slot_, ss);
    render::post_noticef("memfile slot %s", ss.view().data());
  }
}

void MemfileFeature::on_frame(bool menu_open) noexcept {
  if (!menu_open)
    handle_binds();
  if (!game::active_env().valid())
    return;
  retire_inflight_buf();
  step_post_load_jobs();
  if (phase_ == Phase::Idle)
    return;
  phase_frames_++;

  uptr mgr = 0;
  const uptr desc0 = gd_file0_desc(&mgr, nullptr);
  if (phase_ == Phase::SavingReq || phase_ == Phase::SavingWait) {
    step_saving(mgr, desc0);
    return;
  }
  if (phase_ == Phase::CancelEvent) {
    if (!in_cutscene()) {
      if (!mgr || !desc0 || !start_load_now(load_slot_, mgr)) {
        status_.clear();
        set_phase(Phase::Idle);
      }
    } else if (phase_frames_ > kEventCancelTimeout) {
      fail("can't load a memfile: cutscene didn't end");
    }
    return;
  }

  const auto& st = store().slots[load_slot_];
  const bool loading = gd_flag(kFIsLoadingBanc);
  if (loading || !link_actor())
    saw_unload_ = true;

  switch (phase_) {
    case Phase::FastWaitGd:
    case Phase::FastMovePre:
    case Phase::FastWaitReset:
      step_fast_load(st, desc0);
      break;
    case Phase::WaitLoading:
    case Phase::FullWaitGd:
    case Phase::WaitArrival:
    case Phase::WaitSettle:
      step_full_load(st, mgr, desc0, loading);
      break;
    default:
      step_post_move(st);
      break;
  }
}

// --- SD card export/import -----------------------------------------------------------------------

bool MemfileFeature::export_slot(usize idx, platform::IFileSystem& fs, std::string_view path,
                                 std::string_view name) noexcept {
  if (idx >= kMemfileSlots || !store().slots[idx].occupied || !store().slots[idx].save_buf) {
    render::post_notice("that memfile is empty");
    return false;
  }
  retire_inflight_buf();
  if (busy() || inflight_save_buf_) {
    render::post_notice("memfile is busy");
    return false;
  }
  FixedString<kMemfileNameMax + 1> nbuf{};
  nbuf.assign(name);
  (void)platform::ensure_dir_path(fs, kSzmDir);
  if (auto f = fs.open_scoped_file(path, platform::OpenMode::Read); f.has_value()) {
    render::post_noticef("%s is already a memfile on the SD card", nbuf.c_str());
    return false;
  }
  auto buf = encode_szm_alloc(store().slots[idx], name, active_game_version(), kBuildVersion, g_memfile_pool);
  if (!buf) {
    render::post_notice("not enough memory to export that memfile");
    return false;
  }
  if (!fs.write_file(path, buf->span()).has_value()) {
    (void)fs.delete_file(path);
    render::post_notice("couldn't write the memfile to the SD card");
    return false;
  }
  platform::log_printf("memfile %d exported: %.*s (%u bytes)", static_cast<int>(idx + 1),
                       static_cast<int>(path.size()), path.data(), static_cast<unsigned>(buf->size()));
  render::post_noticef("memfile %d exported as %s", static_cast<int>(idx + 1), nbuf.c_str());
  return true;
}

bool MemfileFeature::import_slot(usize idx, platform::IFileSystem& fs, std::string_view path) noexcept {
  if (idx >= kMemfileSlots)
    return false;
  end_camera_guard();
  retire_inflight_buf();
  if (phase_ != Phase::Idle || inflight_save_buf_) {
    render::post_notice("memfile is busy");
    return false;
  }
  auto file = fs.open_scoped_file(path, platform::OpenMode::Read);
  if (!file.has_value()) {
    render::post_notice("couldn't open that memfile");
    return false;
  }
  constexpr i64 kSzmFileMax = static_cast<i64>(kGdMaxSaveBuf) + (1 << 20);
  const auto fsize = file->size();
  MemfileBuf buf{};
  bool ok = fsize.has_value() && *fsize > 0 && *fsize <= kSzmFileMax;
  if (ok) {
    buf = MemfileBuf::alloc(g_memfile_pool, static_cast<usize>(*fsize));
    ok = static_cast<bool>(buf);
  }
  if (ok) {
    const auto got = file->read_at(0, buf.span());
    ok = got.has_value() && *got == static_cast<usize>(*fsize);
  }
  if (!ok) {
    render::post_notice(fsize.has_value() && *fsize > kSzmFileMax ? "that file isn't a memfile"
                                                                  : "couldn't read that memfile");
    return false;
  }
  // The decode goes into the staging slot: it's only in use while a save is captured.
  auto& loaded = store().staging;
  loaded.clear();
  auto res = decode_szm(buf.span(), loaded, active_game_version(), g_memfile_pool);
  if (!res.has_value() && res.error() == SzmError::OutOfMemory && store().slots[idx].occupied) {
    loaded.clear();
    if (pool_would_fit_reclaiming(buf.size() + 16384u, store().slots[idx])) {
      store().slots[idx].clear();
      res = decode_szm(buf.span(), loaded, active_game_version(), g_memfile_pool);
    }
  }
  if (!res.has_value()) {
    if (res.error() == SzmError::OutOfMemory)
      platform::log_printf("memfile %d import: out of pool memory for %u-byte file (%u KiB free)",
                           static_cast<int>(idx + 1), static_cast<unsigned>(buf.size()),
                           static_cast<unsigned>(g_memfile_pool.free_bytes() >> 10));
    loaded.clear();
    render::post_notice(szm_error_message(res.error()));
    return false;
  }
  store().slots[idx] = std::move(loaded);
  loaded.clear();
  platform::log_printf("memfile %d imported: %.*s (%s)", static_cast<int>(idx + 1), static_cast<int>(path.size()),
                       path.data(), store().slots[idx].map.c_str());
  return true;
}

// --- remote control ------------------------------------------------------------------------------

bool MemfileFeature::remote_memfile(std::string_view args, StringSink& out) noexcept {
  const auto next_tok = [](std::string_view& s) noexcept { return next_token(s); };

  auto sub = next_tok(args);
  // a slot from 1 to 5, the active one when none is given; kMemfileSlots for anything else
  auto parse_slot = [&](std::string_view tok) noexcept -> usize {
    if (tok.empty())
      return active_slot_;
    const int n = tok.size() == 1 ? static_cast<int>(tok[0] - '1') : -1;
    return (n >= 0 && n < static_cast<int>(kMemfileSlots)) ? static_cast<usize>(n) : kMemfileSlots;
  };
  constexpr std::string_view kSlotWanted = "a slot from 1 to 5";

  if (sub == "save" || sub == "load") {
    const usize idx = parse_slot(next_tok(args));
    if (idx >= kMemfileSlots)
      return app::reply_err(out, "memfile ", sub, ": ", kSlotWanted);
    if (!(sub == "save" ? save_slot(idx) : load_slot(idx)))
      return app::reply_err(out, "memfile ", sub, " ", static_cast<i64>(idx + 1), " failed");
    out.cat("ok");
    return true;
  }
  if (sub == "slot") {
    auto tok = next_tok(args);
    if (!tok.empty()) {
      const usize idx = parse_slot(tok);
      if (idx >= kMemfileSlots)
        return app::reply_err(out, "memfile slot: ", kSlotWanted);
      active_slot_ = idx;
    }
    out.cat(static_cast<i64>(active_slot_ + 1));
    return true;
  }
  if (sub == "status") {
    out.cat(status_.empty() ? std::string_view{"idle"} : status_.view());
    return true;
  }
  if (sub == "clear") {
    const usize idx = parse_slot(next_tok(args));
    if (idx >= kMemfileSlots)
      return app::reply_err(out, "memfile clear: ", kSlotWanted);
    end_camera_guard();  // as a save or load does
    if (phase_ != Phase::Idle)  // a load or save reads the slot's buffers every frame
      return app::reply_err(out, "memfile clear: a memfile is being saved or loaded");
    clear_slot(idx);
    out.cat("ok");
    return true;
  }
  if (sub == "fast") {
    const auto tok = next_tok(args);
    if (!tok.empty())
      fast_reload_ = (tok != "0" && tok != "off");
    out.cat(fast_reload_ ? "on" : "off");
    return true;
  }
  return app::reply_err(out, "usage: memfile <save|load|slot|clear|status|fast> [1-5]");
}

std::span<const app::FeatureVerb> MemfileFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{app::feature_verb("memfile", &MemfileFeature::remote_memfile)};
  return kVerbs;
}

}  // namespace gz::features
