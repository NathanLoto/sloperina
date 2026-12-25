// The game's own pictures (see game_image.hpp).
//
// content:/UI/Layout2Archive/Common.Product.100.Nin_Ounce_NVN2.bntx.zs is one zstd frame (no
// dictionary, an 8 MiB window) of a BNTX: its header, then each texture's packaged data. zstd's
// stream decodes it a block at a time; the header is kept until its texture records (BRTI) are
// read, then only the wanted textures' bytes are copied, into memory the GPU makes a pool of, and
// the decoding stops after the last of them (about half way). The pictures are found by name, as
// the game finds them. BNTX, little-endian, offsets from the file's start:
//   +0x20 the platform ("NX  ", or "Ounc" on the Switch 2), +0x24 the texture count, +0x28 where
//     the records' offsets are (u64 each), +0x30 the data block's offset (everything before it is
//     header)
//   a record ("BRTI"): +0x1c the image format (0x2d01 / 0x2d06: ASTC 4x4 unorm / sRGB; 0x1d01:
//     BC4), +0x24 its width, +0x28 its height, +0x34 its packaged layout (8 bytes), +0x50 its
//     data's size, +0x58 its channels' sources (as NVN's swizzle: 0 zero, 1 one, 2..5 r, g, b, a),
//     +0x60 its name's offset (a u16 length, then the characters), +0x70 where its levels' data
//     offsets are (u64 each).
// A picture that isn't there (another version of the game) is left out; the controllers are needed.
//
// The items' icons come after: UI/Tex/Icon/<name>.bntx.zs, each one frame (no dictionary) of a
// BNTX with one ASTC 4x4 texture of that name (341 to 1366 pixels square). Each is decoded as it's
// read (its blocks put in their places: GOBs of 64 bytes x 8 rows, stacked 2^layout[0] high in
// each column of them; on the Switch 2 a GOB's 16-byte sectors go row 0-1 / column / row 2 /
// column 1) and shrunk to kIconSizePx (128) pixels square into its slot of the icons' atlas.
//
// The game's heap is small. Decoding the archive takes about 15 MB of it for a few seconds (its
// 8 MiB window above all, taken at the start with what the decoder needs), so it can't run out
// half way. Each part (the archive's pictures, the icons) goes on without the other, and one that
// ran out of memory is tried again later. Once made, the pictures are kept on the SD card (cache,
// below): later starts read them from there.
#include "render/game_image.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <span>
#include <string_view>

#include "core/alloc.hpp"
#include "core/binary.hpp"
#include "core/string.hpp"
#include "core/version.hpp"
#include "game/astc.hpp"
#include "game/env.hpp"
#include "game/romfs.hpp"
#include "game/zstd.hpp"
#include "platform/fs.hpp"
#include "platform/libc_imports.hpp"
#include "platform/log.hpp"
#include "platform/time.hpp"
#include "render/gpu_ui.hpp"

namespace gz::render {

namespace {

constexpr std::string_view kArchive = "content:/UI/Layout2Archive/Common.Product.100.Nin_Ounce_NVN2.bntx.zs";
constexpr std::string_view kIconDir = "content:/UI/Tex/Icon/";
constexpr u64 kHeaderMax = 4u << 20;      // the most header kept
constexpr u64 kImageMax = 4u << 20;       // a picture's most data
constexpr i32 kImageSideMax = 8192;       // and its most width and height
constexpr usize kImageAlign = 0x10000;    // each picture's place in the memory: NVN's strictest texture alignment
constexpr usize kPage = 0x1000;
constexpr usize kStepBytes = 64u << 10;      // decoded between looks at the clock
constexpr usize kIconStepBytes = 8u << 10;   // an icon's (its blocks decoded too)
constexpr u64 kStepMs = 2;                   // a frame's time for it
constexpr usize kRetryHeadroom = 4u << 20;   // a decoding tried again leaves the game this much more
constexpr unsigned kRetryMax = 8;            // tries after running out of memory, before giving up
// NVN's ASTC 4x4 (the data shown as stored, no sRGB decode, as everything else is drawn) and BC4
constexpr i32 kNvnFormatAstc4x4 = 0x79;
constexpr i32 kNvnFormatBc4 = 0x49;
constexpr u32 kBntxAstc4x4Unorm = 0x2d01;
constexpr u32 kBntxAstc4x4Srgb = 0x2d06;
constexpr u32 kBntxBc4Unorm = 0x1d01;
constexpr u32 kPlatformNx = 0x2020584Eu;    // "NX  "
constexpr u32 kPlatformOunc = 0x636E754Fu;  // "Ounc": the Switch 2's
constexpr u32 kBrtiMagic = 0x49545242u;     // "BRTI"
constexpr u8 kCoveredAlpha = 24;            // a pixel at least this opaque is part of the picture

constexpr usize kShared = kSharedPics;
constexpr usize kPictures = kGamePicCount - 1;  // shared, then icons (picture index = GamePic - 1)
constexpr usize kIcons = kPictures - kShared;
constexpr usize kIconBytes = static_cast<usize>(kIconSizePx * kIconSizePx * 4);
constexpr usize kIconsStaging = kIcons * kIconBytes;  // the icons' slots 1.. of the atlas, as they're filled
static_assert(kIcons + 1 <= static_cast<usize>(kIconAtlasSlots) && kIcons < 128, "an icon slot each, a bit each");

constexpr std::array<std::string_view, kShared> kSharedNames = {{
    "Controller_Pro", "Controller_Grip", "Controller_Console", "OptionBtnThinCursorLine_00",
    "OptionBtnThinCursorGlow_00", "SystemLine_00", "ScrollBar_00", "ScrollBarBase_00",
    "CollectHeartBase_00", "MpGaugeBase_00", "MpGaugeBaseFrame_00", "MpGaugeCenter_00", "MpGaugeSh_00",
    "NumBaseMiniGame_00", "NumBaseMiniGameDeco_00",
}};
constexpr usize kPro = 0, kGrip = 1, kConsole = 2;
constexpr usize kHeart = std::to_underlying(GamePic::Heart) - 1;
constexpr usize kGaugeFill = std::to_underlying(GamePic::GaugeFill) - 1;
constexpr usize kRomfsIconCount = kIcons;

// RomFS icon asset names (content:/UI/Tex/Icon/<name>.bntx.zs).
constexpr std::array<std::string_view, kRomfsIconCount> kIconNames = {{
    "Obj_Rupee_Green",              // Rupee
    "Item_FairyBless_MP",           // Magic
    "Item_DekuStick",               // Stick
    "Item_DekuNut",                 // Nut
    "Item_DekuSeed",                // Seed
    "Item_Bomb",                    // Bomb
    "Item_Arrow_Normal",            // Arrow
    "Item_Bombchu",                 // Bombchu
    "Item_MagicBean",               // Bean
    "Item_Boomerang",               // Boomerang
    "Weapon_Range_SlingShot",       // Slingshot
    "Weapon_Range_Bow",             // Bow
    "Item_Hammer",                  // Hammer
    "Item_Arrow_Fire",              // ArrowFire
    "Item_Arrow_Ice",               // ArrowIce
    "Item_Arrow_Light",             // ArrowLight
    "Item_Hookshot",                // Hookshot
    "Item_DinFire",                 // Din
    "Item_FaroreWind",              // Farore
    "Item_NayruLove",               // Nayru
    "Item_Ocarina_Fairy",           // OcarinaFairy
    "Item_Ocarina_Time",            // OcarinaTime
    "Item_Bottle",                  // Bottle
    "Weapon_Sword_Kokiri",          // SwordKokiri
    "Weapon_Sword_Master",          // SwordMaster
    "Weapon_Sword_Giant",           // SwordGiant
    "Weapon_Shield_Deku",           // ShieldDeku
    "Weapon_Shield_Hylian",         // ShieldHylian
    "Weapon_Shield_Mirror",         // ShieldMirror
    "Armor_Adult_Goron",            // TunicGoron
    "Armor_Adult_Zora",             // TunicZora
    "Armor_Adult_HeavyBoot",        // BootsIron
    "Armor_Adult_HoverBoot",        // BootsHover
    "Armor_GlassTruth",             // Lens
    "Item_AgonyStone",              // Agony
    "Item_Token_Gerudo",            // GerudoCard
    "Armor_Child_Gauntlet_Goron",   // Bracelet
    "Armor_Adult_Gauntlet_Silver",  // Gauntlets
    "Item_Scale_Silver",            // Scale
    "Item_Token_Gold",              // Skulltula
    "Item_FairyBless_DefenseDouble",// Defense
    "Item_Wallet_Small",            // Wallet
    "Item_BombBag_Small",           // BombBag
    "Item_Quiver_Small",            // Quiver
    "Item_BulletBag_Small",         // BulletBag
    "Item_StickBag_Small",          // StickBag
    "Item_NutBag_Small",            // NutBag
    "Item_Longshot",                // Longshot
    "Weapon_Sword_BrokenGiant",     // SwordBroken
    "Weapon_Sword_Biggoron",        // SwordBiggoron
    "Armor_Adult_Gauntlet_Gold",    // GauntletsGold
    "Item_Scale_Gold",              // ScaleGold
    "Item_FairyBless_MPDouble",     // MagicDouble
    "Item_Bottle_GreenPotion",      // PotionGreen
    "Item_ScrubBusinessSeed",       // ScrubSeed
    "Armor_Child_Mask_Keaton",      // MaskKeaton
    "Armor_Child_Mask_Skull",       // MaskSkull
    "Armor_Child_Mask_Spooky",      // MaskSpooky
    "Armor_Child_Mask_Bunny",       // MaskBunny
    "Armor_Child_Mask_Goron",       // MaskGoron
    "Armor_Child_Mask_Zora",        // MaskZora
    "Armor_Child_Mask_Gerudo",      // MaskGerudo
    "Armor_Child_Mask_Truth",       // MaskTruth
    "Armor_Child_Mask_Amiibo0",     // MaskFairyKid
    "Armor_Child_Mask_Amiibo1",     // MaskPrincess
    "Item_Bottle_RedPotion",        // BottleRedPotion
    "Item_Bottle_BluePotion",       // BottleBluePotion
    "Item_Bottle_BlueFire",         // BottleBlueFire
    "Item_Bottle_Fish",             // BottleFish
    "Item_Bottle_Letter",           // BottleLetter
    "Item_Bottle_BigPoe",           // BottleBigPoe
    "Item_Bottle_Poe",              // BottlePoe
    "Item_Bottle_Bug",              // BottleBug
    "Item_Bottle_Fairy",            // BottleFairy
    "Item_Bottle_Milk",             // BottleMilk
    "Item_Bottle_HalfMilk",         // BottleHalfMilk
    "Item_WeirdEgg",                // WeirdEgg
    "Item_AlarmCucco",              // Cucco
    "Item_ZeldaLetter",             // ZeldaLetter
    "Item_PocketEgg",               // PocketEgg
    "Item_PocketCucco",             // PocketCucco
    "Item_CojiroCucco",             // Cojiro
    "Item_OddMushroom",             // OddMushroom
    "Item_OddPowder",               // OddPotion
    "Item_PoacherSaw",              // PoacherSaw
    "Item_BrokenSword",             // BrokenSword
    "Item_Prescription",            // Prescription
    "Item_EyeballFrog",             // EyeballFrog
    "Item_EyeDrop",                 // EyeDrops
    "Item_ClaimCheck",              // ClaimCheck
    "Obj_Armor_Child_Normal",       // TunicKokiri (the wheel's Kokiri tunic)
    "Item_Melody_StormSong",        // BootsKokiri: the mod's romfs icon (tools/iconrender), else none
}};

// picture i's name (shared, then the icons' files and textures)
std::string_view name_of(usize i) noexcept {
  return i < kShared ? kSharedNames[i] : kIconNames[i - kShared];
}

using IconBits = unsigned __int128;  // a bit per icon
constexpr IconBits icon_bit(usize i) noexcept { return IconBits{1} << i; }
constexpr IconBits kAllIcons = (IconBits{1} << kIcons) - 1;

// what's under way, one thing at a time: the shared pictures read from the cache or decoded, the
// icons read from the cache or decoded one file each, a cache file written
enum class Task : u8 { Nothing, ReadShared, DecodeShared, ReadIcons, DecodeIcon, Save };
// the two parts: each waits to be read, is tried again later (after running out of memory), is
// done, or can't be had
enum class PartState : u8 { Waiting, Later, Done, Lost };
struct Part {
  PartState state = PartState::Waiting;
  u64 at = 0;          // Later: when (monotonic ticks)
  unsigned tries = 0;  // the times it ran out of memory
};

struct Want {
  u64 at = 0;   // where its data is in the file
  u64 got = 0;  // how much of it is here
  SharedPicDesc gpu{};
};

constinit Task g_task = Task::Nothing;
constinit Part g_shared{};
constinit Part g_icons{};
constinit usize g_lo = 0, g_hi = 0;  // the pictures the file being read has: [lo, hi)
constinit usize g_icon = 0;          // DecodeIcon: the picture being read
// Default initialization uses RomFile's constexpr constructor and member
// initializers. GCC 14 rejects the redundant {} for its non-literal type.
constinit game::RomFile g_file;
constinit game::ZstdStream* g_stream = nullptr;
constinit GameBuf g_head{};  // the file's start, until the records are read
constinit u64 g_head_len = 0, g_head_need = 0;
constinit bool g_parsed = false;
constinit const char* g_sink_why = nullptr;  // the sink gave up: why
constinit std::array<Want, kPictures> g_want{};
constinit GameBuf g_mem{};  // the shared pictures'
constinit usize g_mem_size = 0;  // what they need (0: not known yet)
// a reason a part is tried again later, like kZstdNoMemory (compared as a pointer)
constexpr char kNoHeadroom[] = "it would leave the game too little memory";
constinit bool g_switch2 = false;  // the file's platform: the Switch 2's ("Ounc") GOB layout

constinit SharedPicBatch g_batch{};
constinit std::atomic<bool> g_batch_ready{false};

// the icon being read: its texture's blocks, a block split between two reads, its shrunk sums
constinit i32 g_tex_w = 0, g_tex_h = 0, g_blocks_w = 0, g_blocks_h = 0, g_gobs_w = 0, g_gob_h = 0;
constinit std::array<u8, 16> g_carry{};
constinit usize g_carried = 0;
constinit std::array<std::array<u32, 4>, kIconSizePx * kIconSizePx> g_sums{};
constinit std::array<u16, kIconSizePx * kIconSizePx> g_counts{};

struct IconMeta {
  std::atomic<bool> ready{false};
  std::array<f32, 4> box{};  // all 0 until computed
};
constinit std::array<IconMeta, kIconAtlasSlots> g_slots{};
constinit std::array<std::array<u8, 4>, kIconAtlasSlots> g_boxes{};  // covered parts, in a slot's pixels
constinit GameBuf g_icon_pixels{};  // the atlas: kIconAtlasSlots slots of kIconSizePx-square RGBA, slot after slot
constinit std::atomic<u32> g_atlas_version{0};
constinit IconBits g_icons_todo = kAllIcons;  // not read yet, or to try again
constinit IconBits g_icons_filled = 0, g_icons_lost = 0;
constinit IconBits g_icons_short = 0;  // out of memory in this pass: tried again in the next
constinit bool g_heart_done = false;
constinit int g_frames = 0;
constinit u64 g_ticks = 0, g_decoded = 0;

constexpr usize round_up(usize n, usize to) noexcept { return (n + to - 1) / to * to; }

// n bytes at `at` are in the header (written so a damaged offset can't wrap around)
bool in_head(u64 at, u64 n) noexcept { return at <= g_head_len && n <= g_head_len - at; }

// the length-prefixed name at `at` of the header is `name`
bool name_is(u64 at, std::string_view name) noexcept {
  if (!in_head(at, 2))
    return false;
  const u64 n = load_le<u16>(g_head.data() + at);
  if (!in_head(at + 2, n) || n != name.size())
    return false;
  return std::memcmp(g_head.data() + at + 2, name.data(), name.size()) == 0;
}

// the texture being shrunk: its size and packaged layout, its sums cleared
void shrink_start(i32 w, i32 h, u8 layout0) noexcept {
  g_tex_w = w;
  g_tex_h = h;
  g_blocks_w = (w + 3) / 4;
  g_blocks_h = (h + 3) / 4;
  g_gobs_w = (g_blocks_w * 16 + 63) / 64;
  g_gob_h = 1 << (layout0 & 7u);
  g_carried = 0;
  g_sums = {};
  g_counts = {};
}

// the wanted pictures' places from the header's records (and g_mem_size, the memory for them);
// false: not the file this knows (g_sink_why says why)
bool parse() noexcept {
  g_sink_why = "its header isn't the one this module knows";
  const u8* head = g_head.data();
  const u32 platform = g_head_len >= 0x48 ? load_le<u32>(head + 0x20) : 0;
  if (platform != kPlatformNx && platform != kPlatformOunc)
    return false;
  const u64 count = load_le<u32>(head + 0x24), table = load_le<u64>(head + 0x28);
  if (!in_head(table, 8 * count))
    return false;
  for (u64 i = 0; i < count; ++i) {
    const u64 r = load_le<u64>(head + table + 8 * i);
    if (!in_head(r, 0x78) || load_le<u32>(head + r) != kBrtiMagic)
      return false;
    for (usize k = g_lo; k < g_hi; ++k) {
      if (g_want[k].gpu.size || !name_is(load_le<u64>(head + r + 0x60), name_of(k)))
        continue;
      const u32 format = load_le<u32>(head + r + 0x1c);
      const u64 levels = load_le<u64>(head + r + 0x70);
      const i32 width = static_cast<i32>(load_le<u32>(head + r + 0x24));
      const i32 height = static_cast<i32>(load_le<u32>(head + r + 0x28));
      const u64 size = load_le<u32>(head + r + 0x50);
      const i32 nvn = format == kBntxBc4Unorm ? kNvnFormatBc4
                      : format == kBntxAstc4x4Unorm || format == kBntxAstc4x4Srgb ? kNvnFormatAstc4x4
                                                                                   : 0;
      if (!nvn || !in_head(levels, 8) || width <= 0 || height <= 0 || width > kImageSideMax ||
          height > kImageSideMax || !size || size > kImageMax)
        return false;
      g_want[k].at = load_le<u64>(head + levels);
      if (g_want[k].at < g_head_need || g_want[k].at > ~u64{0} - size)
        return false;
      g_want[k].gpu = SharedPicDesc{.offset = 0, .size = size, .width = width, .height = height, .format = nvn};
      std::memcpy(g_want[k].gpu.layout.data(), head + r + 0x34, 8);
      for (usize c = 0; c < 4; ++c) {
        const u8 source = head[r + 0x58 + c];
        g_want[k].gpu.swizzle[c] = source <= 5 ? source : static_cast<u8>(c + 2);
      }
      if (k == kGaugeFill)  // the magic meter's green as the health's red
        std::swap(g_want[k].gpu.swizzle[0], g_want[k].gpu.swizzle[1]);
    }
  }
  g_switch2 = platform == kPlatformOunc;
  if (g_task == Task::DecodeIcon) {  // an icon: decoded as it comes (icon_bytes)
    const SharedPicDesc& im = g_want[g_icon].gpu;
    if (!im.size || im.format != kNvnFormatAstc4x4) {
      g_sink_why = im.size ? "not ASTC 4x4" : "no picture of that name in it";
      return false;
    }
    shrink_start(im.width, im.height, im.layout[0]);
    g_sink_why = nullptr;
    return true;
  }
  if (!g_want[kPro].gpu.size || !g_want[kGrip].gpu.size || !g_want[kConsole].gpu.size) {
    g_sink_why = "the controllers' pictures aren't in it";
    return false;
  }
  for (usize k = g_lo; k < g_hi; ++k) {
    if (!g_want[k].gpu.size)
      platform::log_printf("game pictures: no %.*s in this version; left out",
                           static_cast<int>(name_of(k).size()), name_of(k).data());
  }
  usize at = 0;
  for (usize k = g_lo; k < g_hi; ++k) {
    g_want[k].gpu.offset = at;
    at = round_up(at + static_cast<usize>(g_want[k].gpu.size), kImageAlign);
  }
  g_mem_size = round_up(at, kPage);
  g_sink_why = nullptr;
  return true;
}

// every picture of the file found is here (one not found isn't waited for)
bool all_here() noexcept {
  for (usize k = g_lo; k < g_hi; ++k) {
    if (g_want[k].got < g_want[k].gpu.size)
      return false;
  }
  return g_parsed && (g_task == Task::DecodeIcon || g_want[kPro].gpu.size);
}

// one of the texture's blocks, `off` bytes into it: in its place, its texels added to the sums of
// the shrunk icon's pixels they fall in
void icon_block(const u8* block, u64 off) noexcept {
  const u64 per = 512ull * static_cast<u64>(g_gob_h);
  const u64 column = off / per % static_cast<u64>(g_gobs_w), row = off / per / static_cast<u64>(g_gobs_w);
  const u64 gob = off % per / 512, k = off % 512 / 16;  // the GOB in the column, the 16-byte sector in it
  const i32 x16 = g_switch2 ? static_cast<i32>((k >> 2 & 1) | (k >> 4 & 1) << 1)
                            : static_cast<i32>((k >> 1 & 1) | (k >> 4 & 1) << 1);
  const i32 y = g_switch2 ? static_cast<i32>((k & 3) | (k >> 3 & 1) << 2)
                          : static_cast<i32>((k & 1) | (k >> 2 & 3) << 1);
  const i32 bx = static_cast<i32>(column) * 4 + x16;
  const i32 by = static_cast<i32>(row * static_cast<u64>(g_gob_h) + gob) * 8 + y;
  if (bx >= g_blocks_w || by >= g_blocks_h)
    return;  // padding
  std::array<u8, 64> texels{};
  (void)game::astc_decode_block_4x4(std::span<const u8, 16>(block, 16), texels);  // the error colour counts too
  for (i32 i = 0; i < 16; ++i) {
    const i32 x = bx * 4 + i % 4, yy = by * 4 + i / 4;
    if (x >= g_tex_w || yy >= g_tex_h)
      continue;
    const usize at = static_cast<usize>(yy * kIconSizePx / g_tex_h * kIconSizePx + x * kIconSizePx / g_tex_w);
    const u32 a = texels[static_cast<usize>(i) * 4 + 3];
    for (usize c = 0; c < 3; ++c)
      g_sums[at][c] += texels[static_cast<usize>(i) * 4 + c] * a;
    g_sums[at][3] += a;
    ++g_counts[at];
  }
}

// n bytes of the texture from `off`, in order
void icon_bytes(const u8* p, u64 off, usize n) noexcept {
  while (n) {
    if (g_carried || n < 16) {  // a block split between reads
      const usize take = std::min(16 - g_carried, n);
      std::memcpy(g_carry.data() + g_carried, p, take);
      g_carried += take;
      p += take;
      off += take;
      n -= take;
      if (g_carried == 16) {
        icon_block(g_carry.data(), off - 16);
        g_carried = 0;
      }
      continue;
    }
    icon_block(p, off);
    p += 16;
    off += 16;
    n -= 16;
  }
}

void set_box(usize slot) noexcept {
  constexpr f32 inv = 1.0f / static_cast<f32>(kIconSizePx);
  for (usize i = 0; i < 4; ++i)
    g_slots[slot].box[i] = static_cast<f32>(g_boxes[slot][i]) * inv;
}

void slot_filled(usize slot) noexcept {
  set_box(slot);
  g_slots[slot].ready.store(true, std::memory_order_release);
  g_atlas_version.fetch_add(1u, std::memory_order_release);
}

// the shrunk icon into its slot of the atlas (its colour the average of its texels', weighted by
// their alpha), and the part of it the picture covers
void icon_finish(usize slot) noexcept {
  u8* dst = g_icon_pixels.data() + slot * kIconBytes;
  i32 x0 = kIconSizePx, y0 = kIconSizePx, x1 = 0, y1 = 0;
  for (i32 i = 0; i < kIconSizePx * kIconSizePx; ++i) {
    u8* px = dst + static_cast<usize>(i) * 4;
    const u32 a = g_sums[static_cast<usize>(i)][3];
    for (usize c = 0; c < 3; ++c)
      px[c] = a ? static_cast<u8>(g_sums[static_cast<usize>(i)][c] / a) : 0;
    const u32 cnt = g_counts[static_cast<usize>(i)];
    px[3] = cnt ? static_cast<u8>(a / cnt) : 0;
    if (px[3] >= kCoveredAlpha) {
      const i32 x = i % kIconSizePx, y = i / kIconSizePx;
      x0 = std::min(x0, x);
      y0 = std::min(y0, y);
      x1 = std::max(x1, x + 1);
      y1 = std::max(y1, y + 1);
    }
  }
  if (x1 <= x0 || y1 <= y0) {  // nothing covered: all of it
    x0 = y0 = 0;
    x1 = y1 = kIconSizePx;
  }
  g_boxes[slot] = {static_cast<u8>(x0), static_cast<u8>(y0), static_cast<u8>(x1), static_cast<u8>(y1)};
}

// the icons' atlas; false: out of memory
bool icons_atlas() noexcept {
  if (g_icon_pixels)
    return true;
  g_icon_pixels = GameBuf::alloc(static_cast<usize>(kIconAtlasSlots) * kIconBytes, kPage);
  if (!g_icon_pixels)
    return false;
  std::memset(g_icon_pixels.data(), 0, g_icon_pixels.size());
  return true;
}

// the heart (a picture of the shared archive) shrunk into the atlas's slot 0, as the menu draws it
void heart_to_atlas() noexcept {
  const SharedPicDesc& im = g_want[kHeart].gpu;
  if (g_heart_done || !im.size || im.format != kNvnFormatAstc4x4 || !g_mem || !icons_atlas())
    return;
  shrink_start(im.width, im.height, im.layout[0]);
  icon_bytes(g_mem.data() + im.offset, 0, static_cast<usize>(im.size) & ~usize{15});
  icon_finish(0);
  slot_filled(0);
  g_heart_done = true;
}

// the shared pictures' memory, g_mem_size bytes, zeroed; false: out of memory
bool take_mem() noexcept {
  if (g_mem && g_mem.size() == g_mem_size)
    return true;
  g_mem = GameBuf{};
  g_mem = GameBuf::alloc(g_mem_size, kPage);
  if (!g_mem)
    return false;
  std::memset(g_mem.data(), 0, g_mem_size);
  return true;
}

// with everything taken: tried again (the game may be in the middle of a scene), it leaves the
// game kRetryHeadroom more
bool headroom() noexcept {
  if (!g_shared.tries)
    return true;
  void* room = aligned_alloc(kPage, kRetryHeadroom);
  free(room);
  return room != nullptr;
}

// the file's bytes [at, at + n), in order: the header kept, then the pictures' data copied (the
// shared archive's) or decoded (an icon's)
bool sink(void*, u64 at, const u8* data, usize n) noexcept {
  g_decoded = at + n;
  if (!g_parsed) {
    if (!g_head) {  // the first block: the header's size is in it
      g_head_need = at == 0 && n >= 0x38 ? load_le<u64>(data + 0x30) : 0;
      if (g_head_need < 0x48 || g_head_need > kHeaderMax) {
        g_sink_why = "its header isn't the one this module knows";
        return false;
      }
      g_head = GameBuf::alloc(static_cast<usize>(g_head_need), 16);
      if (!g_head) {
        g_sink_why = game::kZstdNoMemory;
        return false;
      }
    }
    if (at < g_head_need) {
      const usize k = g_head_need - at < n ? static_cast<usize>(g_head_need - at) : n;
      std::memcpy(g_head.data() + at, data, k);
      g_head_len = at + k;
    }
    if (g_head_len < g_head_need)
      return true;
    g_parsed = parse();
    g_head = GameBuf{};  // the records are read: the pictures' memory instead
    if (!g_parsed)
      return false;
    if (g_task == Task::DecodeShared) {
      const bool had = g_mem && g_mem.size() == g_mem_size;  // taken with the stream (a try again), and checked then
      if (!take_mem()) {
        g_sink_why = game::kZstdNoMemory;
        return false;
      }
      if (!had && !headroom()) {
        g_sink_why = kNoHeadroom;
        return false;
      }
    }
  }
  for (usize k = g_lo; k < g_hi; ++k) {
    const u64 from = std::max(at, g_want[k].at);
    const u64 to = std::min(at + n, g_want[k].at + g_want[k].gpu.size);
    if (from < to) {
      if (g_task == Task::DecodeIcon)
        icon_bytes(data + (from - at), from - g_want[k].at, static_cast<usize>(to - from));
      else
        std::memcpy(g_mem.data() + g_want[k].gpu.offset + (from - g_want[k].at), data + (from - at),
                    static_cast<usize>(to - from));
      g_want[k].got += to - from;
    }
  }
  return !all_here();
}

usize read_file(void*, u64 at, u8* buf, usize n) noexcept { return g_file.read_at(at, {buf, n}); }

void close_all() noexcept {
  game::zstd_stream_free(g_stream);
  g_stream = nullptr;
  g_file.close();
  g_head = GameBuf{};
  g_head_len = g_head_need = 0;
  g_parsed = false;
}

// an icon's file: content:/UI/Tex/Icon/<name>.bntx.zs
FixedString<128> icon_path(usize k) noexcept {
  FixedString<128> path(kIconDir);
  path.cat(name_of(k), ".bntx.zs");
  return path;
}

// a frame's time is up
bool time_up(u64 start) noexcept {
  return platform::monotonic_ticks() - start >= platform::tick_frequency() * kStepMs / 1000;
}

u32 ms_of(u64 ticks) noexcept {
  const u64 f = platform::tick_frequency();
  return f ? static_cast<u32>(ticks * 1000 / f) : 0;
}

// --- trying again: after running out of memory, a little later, then less and less often --------

constexpr std::array<u16, 5> kRetrySeconds = {10, 30, 60, 120, 300};

// why (kZstdNoMemory or kNoHeadroom): later, or lost after kRetryMax tries; false: lost
bool try_later(Part& part, const char* what, const char* why) noexcept {
  if (++part.tries > kRetryMax) {
    platform::log_printf("game pictures: %s: %s; given up after %u tries", what, why, kRetryMax);
    part.state = PartState::Lost;
    return false;
  }
  const unsigned secs = kRetrySeconds[part.tries <= kRetrySeconds.size() ? part.tries - 1 : kRetrySeconds.size() - 1];
  part.at = platform::monotonic_ticks() + platform::tick_frequency() * secs;
  part.state = PartState::Later;
  platform::log_printf("game pictures: %s: %s; trying again in %u s", what, why, secs);
  return true;
}

bool retryable(const char* why) noexcept { return why == game::kZstdNoMemory || why == kNoHeadroom; }

bool due(const Part& part) noexcept {
  return part.state == PartState::Waiting ||
         (part.state == PartState::Later && platform::monotonic_ticks() >= part.at);
}

// --- the cache: the pictures as they end up, on the SD card ---------------------------------------
// One file each for the shared pictures (as they're drawn) and for the icons' atlas, named after
// the game's version: a header, then the data. The header says what the file was made from (key:
// this module's version and layout, the pictures' names, and the archive's size or the icon files'
// sizes) and holds a checksum of it all; it's written last, so a file cut short is never taken. A
// file that isn't right is deleted and made afresh, and not read again this session. The SD card's
// data goes through `g_bounce`: memory the file system uses for a call is locked meanwhile, and the
// pictures' memory may be made into the GPU's at any moment (on the render thread).
constexpr u32 kCacheMagic = 0x31434950u;  // "PIC1"
constexpr u32 kCacheFormat = 1;           // one more whenever the layout or what's in it changes
constexpr u64 kCacheMax = 64u << 20;
constexpr usize kCacheStep = 64u << 10;   // read or written between looks at the clock
constexpr u64 kHashStart = 0xcbf29ce484222325ull;
constexpr u64 kHashPrime = 0x100000001b3ull;

struct CacheHead {
  u32 magic = 0, format = 0;
  u64 key = 0;
  u64 size = 0;  // the data's, after the header
  u64 sum = 0;   // of the header (its magic and sum 0) and the data
  std::array<SharedPicDesc, kShared> images{};   // the shared pictures' places in the data
  std::array<std::array<u8, 4>, kIcons> boxes{};  // the icons' covered parts
  u64 filled_lo = 0, filled_hi = 0;               // the icons' slots that have one
  u32 switch2 = 0;                                // the shared pictures' GOB layout is the Switch 2's
  u32 pad = 0;
};

enum CacheKind : usize { kCacheShared, kCacheIcons };
constexpr std::array<std::string_view, 2> kCacheKinds = {"pictures", "icons"};

struct Cache {
  FixedString<96> path;
  platform::FsFileHandle file{};
  bool open = false;
  CacheHead head{};
  u8* data = nullptr;
  usize done = 0;
  u64 sum = 0;
};
constinit Cache g_cache{};
constinit std::array<bool, 2> g_cache_off{};  // a file that wasn't right was dropped: not read again this session
constinit std::array<u64, 2> g_keys{};        // what each kind is made from
constinit usize g_icon_sizes_at = kShared;     // the icons' key: the icon files' sizes hashed up to here
alignas(64) constinit std::array<u8, kCacheStep> g_bounce{};

// FNV-1a, 8 bytes at a time, each step's high bits folded back so a change anywhere reaches all of them
u64 hash(u64 h, const void* data, usize n) noexcept {
  const auto* p = static_cast<const u8*>(data);
  for (; n >= 8; p += 8, n -= 8) {
    h = (h ^ load_le<u64>(p)) * kHashPrime;
    h ^= h >> 32;
  }
  for (; n; ++p, --n)
    h = (h ^ *p) * kHashPrime;
  return h;
}

// the start of a key: this module's version and how the pictures are kept, and the names [from, to)
u64 key_start(usize from, usize to) noexcept {
  const std::array<u32, 8> layout = {kCacheFormat, static_cast<u32>(sizeof(CacheHead)),
                                     static_cast<u32>(sizeof(SharedPicDesc)), static_cast<u32>(kImageAlign),
                                     static_cast<u32>(kIconSizePx), static_cast<u32>(kIconAtlasCols),
                                     static_cast<u32>(kIconAtlasRows), kCoveredAlpha};
  u64 h = hash(kHashStart, layout.data(), sizeof(layout));
  h = hash(h, kBuildVersion, sizeof(kBuildVersion));
  for (usize k = from; k < to; ++k) {
    const std::string_view n = name_of(k);
    h = hash(h, n.data(), n.size());
    h = hash(h, "", 1);
  }
  return h;
}

platform::IFileSystem* sd() noexcept {
  auto& fs = platform::sd_fs();
  return fs.is_mounted() || fs.mount() ? &fs : nullptr;
}

// the cache can be used: the SD card is there, and this kind's file hasn't been dropped
bool cache_usable(usize kind) noexcept { return sd() && !g_cache_off[kind]; }

u64 head_sum(const CacheHead& in) noexcept {
  CacheHead h = in;
  h.magic = 0;
  h.sum = 0;
  return hash(kHashStart, &h, sizeof(h));
}

// cache/<kind>-<game version><tail>
FixedString<96> cache_file(usize kind, std::string_view tail) noexcept {
  const auto& env = game::active_env();
  const std::string_view version = env.build ? env.build->version : std::string_view("game");
  FixedString<96> path(platform::sd_path<"cache/">());
  path.cat(kCacheKinds[kind], "-", version, tail);
  return path;
}

// cache/<kind>-<game version>.bin: a file of another layout or module version under the name has
// another key in its header, and cache_open drops it
void cache_path(usize kind) noexcept { g_cache.path = cache_file(kind, ".bin"); }

void cache_close() noexcept {
  if (g_cache.open)
    platform::sd_fs().close_file(g_cache.file);
  g_cache.open = false;
}

// the file isn't right: deleted, to be made afresh, and not read again this session
void cache_drop(usize kind, const char* why) noexcept {
  cache_close();
  platform::log_printf("game pictures: %s: %s; made afresh", g_cache.path.c_str(), why);
  (void)platform::sd_fs().delete_file(g_cache.path.view());
  g_cache_off[kind] = true;
}

// opens a cache file and reads its header: true if it's this game's, made from these files
bool cache_open(usize kind) noexcept {
  if (!cache_usable(kind))
    return false;
  auto& fs = platform::sd_fs();
  cache_path(kind);
  auto fh = fs.open_file(g_cache.path.view(), platform::OpenMode::Read);
  if (!fh.has_value())
    return false;  // not made yet
  g_cache.file = *fh;
  g_cache.open = true;
  g_cache.head = CacheHead{};
  const auto size = fs.file_size(g_cache.file);
  const auto got = fs.read_at(g_cache.file, 0, {g_bounce.data(), sizeof(CacheHead)});
  if (got.has_value() && *got == sizeof(CacheHead))
    std::memcpy(&g_cache.head, g_bounce.data(), sizeof(CacheHead));
  const CacheHead& h = g_cache.head;
  if (!size.has_value() || !got.has_value() || *got != sizeof(CacheHead) || h.magic != kCacheMagic ||
      h.format != kCacheFormat || h.key != g_keys[kind] || h.size > kCacheMax ||
      static_cast<u64>(*size) != sizeof(CacheHead) + h.size) {
    cache_drop(kind, "it's from another version, or it was cut short");
    return false;
  }
  g_cache.done = 0;
  g_cache.sum = head_sum(h);
  return true;
}

// reads more of the data into g_cache.data: 1 more to come, 0 all of it (and right), -1 not right (dropped)
int cache_read(usize kind, u64 start) noexcept {
  auto& fs = platform::sd_fs();
  while (g_cache.done < g_cache.head.size && !time_up(start)) {
    const usize n = std::min<u64>(g_cache.head.size - g_cache.done, kCacheStep);
    const auto got = fs.read_at(g_cache.file, static_cast<i64>(sizeof(CacheHead) + g_cache.done), {g_bounce.data(), n});
    if (!got.has_value() || *got != n) {
      cache_drop(kind, "it can't be read");
      return -1;
    }
    std::memcpy(g_cache.data + g_cache.done, g_bounce.data(), n);
    g_cache.sum = hash(g_cache.sum, g_bounce.data(), n);
    g_cache.done += n;
  }
  if (g_cache.done < g_cache.head.size)
    return 1;
  cache_close();
  if (g_cache.sum != g_cache.head.sum) {
    cache_drop(kind, "it's damaged");
    return -1;
  }
  return 0;
}

// starts writing a cache file of `size` bytes of `data`, g_cache.head's pictures filled in: false if
// it can't. The file grows as it's written.
bool cache_start(usize kind, u8* data, usize size) noexcept {
  platform::IFileSystem* fs = sd();
  if (!fs)
    return false;
  cache_path(kind);
  g_cache.head.magic = 0;
  g_cache.head.format = kCacheFormat;
  g_cache.head.key = g_keys[kind];
  g_cache.head.size = size;
  g_cache.head.sum = 0;
  (void)fs->create_dir(platform::kSdDir);  // these fail harmlessly if they're there
  (void)fs->create_dir(platform::sd_path<"cache">());
  (void)fs->delete_file(g_cache.path.view());
  // cache/<kind>-<game version>-cpp.bin, the name other builds of this module keep the kind under,
  // is never read here: deleted with it, so it doesn't stay on the card
  (void)fs->delete_file(cache_file(kind, "-cpp.bin").view());
  auto fh = fs->create_file(g_cache.path.view(), 0).has_value()
                ? fs->open_file(g_cache.path.view(), platform::OpenMode::Write | platform::OpenMode::AllowAppend)
                : Result<platform::FsFileHandle, platform::FsError>(Err(platform::FsError::IoError));
  if (!fh.has_value()) {
    platform::log_printf("game pictures: couldn't write %s", g_cache.path.c_str());
    return false;
  }
  g_cache.file = *fh;
  g_cache.open = true;
  std::memcpy(g_bounce.data(), &g_cache.head, sizeof(CacheHead));
  if (!fs->write_at(g_cache.file, 0, {g_bounce.data(), sizeof(CacheHead)}, false).has_value()) {  // no magic yet
    cache_close();
    (void)fs->delete_file(g_cache.path.view());
    platform::log_printf("game pictures: couldn't write %s", g_cache.path.c_str());
    return false;
  }
  g_cache.data = data;
  g_cache.done = 0;
  g_cache.sum = head_sum(g_cache.head);
  return true;
}

// writes more of it, the header last: 1 more to come, 0 done, -1 it can't be written (deleted)
int cache_write(u64 start) noexcept {
  auto& fs = platform::sd_fs();
  bool failed = false;
  while (g_cache.done < g_cache.head.size && !time_up(start)) {
    const usize n = std::min<u64>(g_cache.head.size - g_cache.done, kCacheStep);
    std::memcpy(g_bounce.data(), g_cache.data + g_cache.done, n);
    if (!fs.write_at(g_cache.file, static_cast<i64>(sizeof(CacheHead) + g_cache.done), {g_bounce.data(), n}, false)
             .has_value()) {
      failed = true;
      break;
    }
    g_cache.sum = hash(g_cache.sum, g_bounce.data(), n);
    g_cache.done += n;
  }
  if (!failed && g_cache.done < g_cache.head.size)
    return 1;
  if (!failed) {
    g_cache.head.sum = g_cache.sum;
    g_cache.head.magic = kCacheMagic;
    std::memcpy(g_bounce.data(), &g_cache.head, sizeof(CacheHead));
    failed = !fs.write_at(g_cache.file, 0, {g_bounce.data(), sizeof(CacheHead)}, true).has_value();
  }
  cache_close();
  if (failed) {
    (void)fs.delete_file(g_cache.path.view());
    platform::log_printf("game pictures: couldn't write %s", g_cache.path.c_str());
    return -1;
  }
  platform::log_printf("game pictures: kept in %s for the next start", g_cache.path.c_str());
  return 0;
}

// --- the shared archive's pictures ---------------------------------------------------------------

void publish_shared() noexcept {
  for (usize k = 0; k < kShared; ++k)
    g_batch.pics[k] = g_want[k].gpu;
  g_batch.mem = g_mem.data();
  g_batch.size = g_mem_size;
  g_batch.ready = true;
  g_batch_ready.store(true, std::memory_order_release);
  g_shared.state = PartState::Done;
  heart_to_atlas();
}

// the cache's pictures fit in its data, and the controllers are there
bool cached_shared_ok() noexcept {
  const CacheHead& h = g_cache.head;
  if (!h.size || h.size % kPage)
    return false;
  for (usize k = 0; k < kShared; ++k) {
    const SharedPicDesc& im = h.images[k];
    if (!im.size)
      continue;
    if (im.offset % kImageAlign || im.size > kImageMax || im.size > h.size || im.offset > h.size - im.size ||
        im.width <= 0 || im.height <= 0 || im.width > kImageSideMax || im.height > kImageSideMax ||
        (im.format != kNvnFormatAstc4x4 && im.format != kNvnFormatBc4))
      return false;
  }
  return h.images[kPro].size && h.images[kGrip].size && h.images[kConsole].size;
}

constexpr const char* kSharedWhat = "the menus' and controllers' pictures";

void shared_failed(const char* why) noexcept {
  close_all();
  g_mem = GameBuf{};
  if (retryable(why)) {
    if (why == game::kZstdNoMemory && g_decoded)
      platform::log_printf("game pictures: %.*s: out of memory after %u KiB", static_cast<int>(kArchive.size()),
                           kArchive.data(), static_cast<unsigned>(g_decoded >> 10));
    if (!try_later(g_shared, kSharedWhat, why))
      platform::log_printf("game pictures: the input display keeps its glyphs");
    return;
  }
  platform::log_printf("game pictures: %.*s: %s (after %u KiB); the input display keeps its glyphs",
                       static_cast<int>(kArchive.size()), kArchive.data(), why ? why : "error",
                       static_cast<unsigned>(g_decoded >> 10));
  g_shared.state = PartState::Lost;
}

void start_shared() noexcept {
  g_lo = 0;
  g_hi = kShared;
  for (usize k = 0; k < kShared; ++k)
    g_want[k] = Want{};
  g_decoded = g_ticks = 0;
  g_frames = 0;
  g_sink_why = nullptr;
  g_file = game::RomFile::open(kArchive);
  if (!g_file) {
    shared_failed("can't open it");
    return;
  }
  const i64 size = g_file.size();
  g_keys[kCacheShared] = hash(key_start(0, kShared), &size, sizeof(size));
  if (cache_open(kCacheShared)) {
    if (!cached_shared_ok()) {
      cache_drop(kCacheShared, "its pictures aren't right");
    } else {
      close_all();  // the archive isn't needed
      g_mem_size = static_cast<usize>(g_cache.head.size);
      if (!take_mem()) {
        cache_close();
        shared_failed(game::kZstdNoMemory);
        return;
      }
      g_cache.data = g_mem.data();
      g_task = Task::ReadShared;
      return;
    }
  }
  // tried again with its size known: the pictures' memory first, all of it at once with the stream
  if (g_shared.tries && g_mem_size && !take_mem()) {
    shared_failed(game::kZstdNoMemory);
    return;
  }
  const char* why = nullptr;
  g_stream = game::zstd_stream_new(read_file, nullptr, &why);
  if (!g_stream) {
    shared_failed(why);
    return;
  }
  if (g_mem && !headroom()) {
    shared_failed(kNoHeadroom);
    return;
  }
  g_task = Task::DecodeShared;
}

// --- the icons -------------------------------------------------------------------------------------

constexpr const char* kIconsWhat = "the items' icons";

// the icons' key, a few files a frame: the sizes of their files; false: not all of them yet
bool icons_key(u64 start) noexcept {
  if (g_icon_sizes_at == kShared)
    g_keys[kCacheIcons] = key_start(kShared, kPictures);
  for (; g_icon_sizes_at < kPictures && !time_up(start); ++g_icon_sizes_at) {
    const game::RomFile f = game::RomFile::open(icon_path(g_icon_sizes_at).view());
    const i64 size = f ? f.size() : -1;
    g_keys[kCacheIcons] = hash(g_keys[kCacheIcons], &size, sizeof(size));
  }
  return g_icon_sizes_at == kPictures;
}

// opens icon k's file with a stream: 1 open, 0 left out (not in this version, or not readable),
// -1 out of memory
int open_icon(usize k) noexcept {
  const auto path = icon_path(k);
  g_file = game::RomFile::open(path.view());
  if (!g_file) {
    platform::log_printf("game pictures: no icon %.*s in this version; left out",
                         static_cast<int>(name_of(k).size()), name_of(k).data());
    return 0;
  }
  const char* why = nullptr;
  g_stream = game::zstd_stream_new(read_file, nullptr, &why);
  if (g_stream) {
    g_lo = k;
    g_hi = k + 1;
    g_want[k] = Want{};
    g_sink_why = nullptr;
    return 1;
  }
  close_all();
  if (why == game::kZstdNoMemory)
    return -1;
  platform::log_printf("game pictures: %s: %s; left out", path.c_str(), why ? why : "can't read it");
  return 0;
}

int popcount(IconBits b) noexcept {
  return std::popcount(static_cast<u64>(b)) + std::popcount(static_cast<u64>(b >> 64));
}

void icons_done() noexcept {
  g_icons.state = PartState::Done;
  platform::log_printf("game pictures: %d icons in %u ms over %d frames", popcount(g_icons_filled), ms_of(g_ticks),
                       g_frames);
}

// the icons not done yet after a pass: tried again later, or given up (then left out)
void icons_later() noexcept {
  if (!try_later(g_icons, kIconsWhat, game::kZstdNoMemory)) {
    g_icons_lost |= g_icons_todo;
    g_icons_todo = 0;
  }
}

// the icons' slots 1.. of the atlas (the heart's 0 is the shared archive's)
u8* icons_staging() noexcept { return g_icon_pixels.data() + kIconBytes; }

// the next icon still to read from k on, open to read; at the end of the pass, the icons are done
// (and kept in the cache), or the ones that ran out of memory are tried again later
void next_icon(usize k) noexcept {
  g_task = Task::Nothing;
  for (; k < kPictures; ++k) {
    const IconBits bit = icon_bit(k - kShared);
    if (!(g_icons_todo & bit) || (g_icons_short & bit))
      continue;
    const int open = open_icon(k);
    if (open > 0) {
      g_icon = k;
      g_task = Task::DecodeIcon;
      return;
    }
    if (open < 0) {  // this one later, the others now
      g_icons_short |= bit;
      continue;
    }
    g_icons_todo &= ~bit;
    g_icons_lost |= bit;
  }
  g_icons_short = 0;
  if (g_icons_todo) {
    icons_later();
    return;
  }
  icons_done();
  g_cache.head = CacheHead{};
  for (usize i = 0; i < kIcons; ++i)
    g_cache.head.boxes[i] = g_boxes[i + 1];
  g_cache.head.filled_lo = static_cast<u64>(g_icons_filled);
  g_cache.head.filled_hi = static_cast<u64>(g_icons_filled >> 64);
  if (g_icons_filled && cache_start(kCacheIcons, icons_staging(), kIconsStaging))
    g_task = Task::Save;
}

void start_icons(u64 start) noexcept {
  if (!icons_atlas()) {
    icons_later();
    return;
  }
  if (g_icons_todo == kAllIcons && cache_usable(kCacheIcons)) {  // none read yet: all of them from the cache
    if (!icons_key(start))
      return;  // the rest of the key next frame
    if (cache_open(kCacheIcons)) {
      const IconBits filled = static_cast<IconBits>(g_cache.head.filled_hi) << 64 | g_cache.head.filled_lo;
      if (g_cache.head.size != kIconsStaging || (filled & ~kAllIcons)) {
        cache_drop(kCacheIcons, "its icons aren't right");
      } else {
        g_ticks = 0;
        g_frames = 0;
        g_cache.data = icons_staging();
        g_task = Task::ReadIcons;
        return;
      }
    }
  }
  g_ticks = g_decoded = 0;
  g_frames = 0;
  next_icon(kShared);
}

// an icon's file read: into its slot, handed over at once (or left out, or tried again later)
void icon_read(int more, const char* why) noexcept {
  const IconBits bit = icon_bit(g_icon - kShared);
  const bool no_memory = (more < 0 && why == game::kZstdNoMemory) || g_sink_why == game::kZstdNoMemory;
  if (no_memory) {
    g_icons_short |= bit;
  } else if (more < 0 || !all_here() || !g_want[g_icon].gpu.size) {
    platform::log_printf("game pictures: icon %.*s: %s; left out", static_cast<int>(name_of(g_icon).size()),
                         name_of(g_icon).data(),
                         more < 0 && why ? why : g_sink_why ? g_sink_why : "no picture of that name in it");
    g_icons_lost |= bit;
    g_icons_todo &= ~bit;
  } else {
    const usize slot = g_icon - kShared + 1;
    icon_finish(slot);
    slot_filled(slot);
    g_icons_filled |= bit;
    g_icons_todo &= ~bit;
  }
  close_all();
  next_icon(g_icon + 1);
}

}  // namespace

// --- each frame ------------------------------------------------------------------------------------

bool game_image_lost(GamePic pic) noexcept {
  const usize i = static_cast<usize>(pic) - 1;
  if (pic == GamePic::None || i >= kPictures)
    return true;
  if (i < kShared)
    return g_shared.state == PartState::Lost || (g_shared.state == PartState::Done && !g_want[i].gpu.size);
  return static_cast<bool>(g_icons_lost >> (i - kShared) & 1);
}

void game_image_frame() noexcept {
  if (!gpu_ui_ready())
    return;
  const u64 start = platform::monotonic_ticks();
  if (g_task == Task::Nothing) {
    if (due(g_shared))
      start_shared();  // first: the controllers and the menus' parts
    else if (due(g_icons))
      start_icons(start);
    if (g_task == Task::Nothing)
      return;
  }
  const char* why = nullptr;
  int more = 1;
  switch (g_task) {
    case Task::ReadShared:
      more = cache_read(kCacheShared, start);
      break;
    case Task::ReadIcons:
      more = cache_read(kCacheIcons, start);
      break;
    case Task::Save:
      more = cache_write(start);
      break;
    default:
      while (more == 1 && !time_up(start))
        more = game::zstd_stream_step(g_stream, g_task == Task::DecodeIcon ? kIconStepBytes : kStepBytes, sink,
                                      nullptr, &why);
      break;
  }
  g_ticks += platform::monotonic_ticks() - start;
  ++g_frames;
  if (more == 1)
    return;
  switch (g_task) {
    case Task::ReadShared:
      g_task = Task::Nothing;
      if (more < 0) {  // decoded instead, next frame
        g_mem = GameBuf{};
        return;
      }
      for (usize k = 0; k < kShared; ++k)
        g_want[k].gpu = g_cache.head.images[k];
      g_switch2 = g_cache.head.switch2 != 0;
      publish_shared();
      platform::log_printf("game pictures: read from %s in %u ms over %d frames", g_cache.path.c_str(),
                           ms_of(g_ticks), g_frames);
      return;
    case Task::DecodeShared:
      g_task = Task::Nothing;
      if (more < 0 || !all_here()) {
        shared_failed(more < 0 ? why : g_sink_why ? g_sink_why : "it ended before the pictures");
        return;
      }
      close_all();
      publish_shared();
      platform::log_printf("game pictures: loaded in %u ms over %d frames", ms_of(g_ticks), g_frames);
      g_cache.head = CacheHead{};
      for (usize k = 0; k < kShared; ++k)
        g_cache.head.images[k] = g_want[k].gpu;
      g_cache.head.switch2 = g_switch2 ? 1u : 0u;
      if (cache_start(kCacheShared, g_mem.data(), g_mem_size))
        g_task = Task::Save;
      return;
    case Task::ReadIcons: {
      g_task = Task::Nothing;
      if (more < 0) {  // decoded instead, next frame: no slot is filled, and the atlas starts clean
        std::memset(icons_staging(), 0, kIconsStaging);
        return;
      }
      for (usize i = 0; i < kIcons; ++i)
        g_boxes[i + 1] = g_cache.head.boxes[i];
      g_icons_filled = static_cast<IconBits>(g_cache.head.filled_hi) << 64 | g_cache.head.filled_lo;
      g_icons_lost = kAllIcons & ~g_icons_filled;
      g_icons_todo = 0;
      for (usize i = 0; i < kIcons; ++i) {
        if (g_icons_filled >> i & 1)
          slot_filled(i + 1);
      }
      icons_done();
      return;
    }
    case Task::DecodeIcon:
      icon_read(more, why);
      return;
    default:  // Save: done, or it couldn't be (nothing lost but the next start's time)
      g_task = Task::Nothing;
      return;
  }
}

i32 game_image_icon_slot(GamePic pic) noexcept {
  if (pic == GamePic::Heart)
    return 0;
  const i32 idx = std::to_underlying(pic);
  if (idx >= std::to_underlying(GamePic::Rupee) && idx < static_cast<i32>(kGamePicCount)) {
    const i32 slot = 1 + (idx - std::to_underlying(GamePic::Rupee));
    return slot < kIconAtlasSlots ? slot : -1;
  }
  return -1;
}

std::array<f32, 4> game_image_icon_box(GamePic pic) noexcept {
  const i32 slot = game_image_icon_slot(pic);
  if (slot < 0 || slot >= kIconAtlasSlots || g_slots[static_cast<usize>(slot)].box[2] <= 0.0f)
    return {0.0f, 0.0f, 1.0f, 1.0f};
  return g_slots[static_cast<usize>(slot)].box;
}

const u8* game_image_icon_rgba(GamePic pic) noexcept {
  const i32 slot = game_image_icon_slot(pic);
  if (slot < 0 || slot >= kIconAtlasSlots || !g_icon_pixels)
    return nullptr;
  if (!g_slots[static_cast<usize>(slot)].ready.load(std::memory_order_acquire))
    return nullptr;
  return g_icon_pixels.data() + static_cast<usize>(slot) * kIconBytes;
}

u32 game_image_atlas_version() noexcept { return g_atlas_version.load(std::memory_order_acquire); }

const SharedPicBatch* game_image_shared_batch() noexcept {
  return g_batch_ready.load(std::memory_order_acquire) ? &g_batch : nullptr;
}

}  // namespace gz::render
