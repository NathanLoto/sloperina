#pragma once

#include <array>
#include <string_view>

#include "core/types.hpp"

namespace gz::render {

// Controller picture & item icon IDs (None = 0 for .bss zero-init).
enum class GamePic : i32 {
  None = 0,
  Pro = 1,
  Grip,
  Console,
  CursorLine,
  CursorGlow,
  Line,
  ScrollBar,
  ScrollBase,
  Heart,
  GaugeBase,
  GaugeFrame,
  GaugeFill,
  GaugeShadow,
  Plate,
  PlateRim,
  SharedCount,

  Rupee = SharedCount,
  Magic,
  Stick,
  Nut,
  Seed,
  Bomb,
  Arrow,
  Bombchu,
  Bean,
  Boomerang,
  Slingshot,
  Bow,
  Hammer,
  ArrowFire,
  ArrowIce,
  ArrowLight,
  Hookshot,
  Din,
  Farore,
  Nayru,
  OcarinaFairy,
  OcarinaTime,
  Bottle,
  SwordKokiri,
  SwordMaster,
  SwordGiant,
  ShieldDeku,
  ShieldHylian,
  ShieldMirror,
  TunicGoron,
  TunicZora,
  BootsIron,
  BootsHover,
  Lens,
  Agony,
  GerudoCard,
  Bracelet,
  Gauntlets,
  Scale,
  Skulltula,
  Defense,
  Wallet,
  BombBag,
  Quiver,
  BulletBag,
  StickBag,
  NutBag,
  Longshot,
  SwordBroken,
  SwordBiggoron,
  GauntletsGold,
  ScaleGold,
  MagicDouble,
  PotionGreen,
  ScrubSeed,
  MaskKeaton,
  MaskSkull,
  MaskSpooky,
  MaskBunny,
  MaskGoron,
  MaskZora,
  MaskGerudo,
  MaskTruth,
  MaskFairyKid,
  MaskPrincess,
  BottleRedPotion,
  BottleBluePotion,
  BottleBlueFire,
  BottleFish,
  BottleLetter,
  BottleBigPoe,
  BottlePoe,
  BottleBug,
  BottleFairy,
  BottleMilk,
  BottleHalfMilk,
  WeirdEgg,
  Cucco,
  ZeldaLetter,
  PocketEgg,
  PocketCucco,
  Cojiro,
  OddMushroom,
  OddPotion,
  PoacherSaw,
  BrokenSword,
  Prescription,
  EyeballFrog,
  EyeDrops,
  ClaimCheck,
  TunicKokiri,
  BootsKokiri,
  Count,
};

inline constexpr usize kGamePicCount = std::to_underlying(GamePic::Count);
// The pictures of the game's Common UI archive (Pro .. PlateRim), shared index = GamePic - 1.
inline constexpr usize kSharedPics = std::to_underlying(GamePic::SharedCount) - 1;
inline constexpr i32 kIconSizePx = 128;  // as sharp as the game's wheel draws them
inline constexpr i32 kIconAtlasCols = 10;
inline constexpr i32 kIconAtlasRows = 10;
inline constexpr i32 kIconAtlasSlots = kIconAtlasCols * kIconAtlasRows;
inline constexpr i32 kIconAtlasW = kIconAtlasCols * kIconSizePx;
inline constexpr i32 kIconAtlasH = kIconAtlasRows * kIconSizePx;

// Game thread, every frame once the GPU UI is up: loads some more (a few milliseconds' worth)
// until they're all there. The first start reads them from the game's files (the Common archive
// a block at a time, then each icon's file), later ones from the SD card (sloperinaGZ/cache, made
// by the first). What ran out of memory is tried again later; what can't be had is logged.
void game_image_frame() noexcept;

// Maps a GamePic to its [0..kIconAtlasSlots) atlas slot index (the heart: 0), or -1 if not an icon.
i32 game_image_icon_slot(GamePic pic) noexcept;

// Normalized alpha bounding box [x0, y0, x1, y1] of a loaded icon slot.
std::array<f32, 4> game_image_icon_box(GamePic pic) noexcept;

// Returns the kIconSizePx-square RGBA8 pixels of a loaded icon, or nullptr if not yet loaded.
const u8* game_image_icon_rgba(GamePic pic) noexcept;

// Monotonic counter incremented each time an icon slot is filled.
u32 game_image_atlas_version() noexcept;

// True once `pic` can't come: not in this version of the game, or it couldn't be read.
bool game_image_lost(GamePic pic) noexcept;

// A picture of the Common archive as the game packages it (BNTX), for an NVN texture: its place in
// the batch's memory, its NVN format and packaged layout, its channels' sources. size 0: not there.
struct SharedPicDesc {
  u64 offset = 0;
  u64 size = 0;
  i32 width = 0;
  i32 height = 0;
  i32 format = 0;
  std::array<u8, 8> layout{};
  std::array<u8, 4> swizzle{};
};

struct SharedPicBatch {
  u8* mem = nullptr;  // 4 KiB-aligned, a multiple of 4 KiB bytes, kept
  usize size = 0;
  std::array<SharedPicDesc, kSharedPics> pics{};  // by shared index (GamePic - 1)
  bool ready = false;
};

// The Common archive's pictures once loaded (safe to poll from the render thread), else nullptr.
const SharedPicBatch* game_image_shared_batch() noexcept;

}  // namespace gz::render
