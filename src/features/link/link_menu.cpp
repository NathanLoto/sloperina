#include "features/link/link_menu.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <utility>

#include "app/lang.hpp"
#include "app/job_queue.hpp"
#include "app/remote_args.hpp"
#include "app/settings.hpp"
#include "app/ui/builder.hpp"
#include "core/containers.hpp"
#include "core/hash.hpp"
#include "core/string.hpp"
#include "features/link/age.hpp"
#include "features/debug/menu_keys.hpp"
#include "features/link/hsstore.hpp"
#include "features/views/watches.hpp"
#include "game/env.hpp"
#include "game/gamedata.hpp"
#include "game/generated/data.h"
#include "game/link.hpp"
#include "game/nav_state.hpp"
#include "game/pouch.hpp"
#include "platform/input.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

namespace {

using render::GamePic;

constexpr i32 kUnknown = std::numeric_limits<i32>::min();

constexpr std::string_view kOptionHint = "d-left/right or L: change";

// --- field helpers ------------------------------------------------------------------------------

// A field of any of the simple types, as a number (a bool is 0 or 1).
std::optional<i32> field_get(const field_t& f) noexcept {
  const auto gd = game::active_gamedata();
  if (!gd.has_value())
    return std::nullopt;
  switch (f.type) {
    case FT_INT:
      return gd->get_int(f.hash);
    case FT_BOOL:
      return gd->get_bool(f.hash).transform([](bool b) { return b ? 1 : 0; });
    case FT_ENUM:
      return gd->get_enum(f.hash).transform([](u32 v) { return static_cast<i32>(v); });
    default:
      return std::nullopt;
  }
}

void field_set(const field_t& f, i32 value) noexcept {
  const auto gd = game::active_gamedata();
  if (!gd.has_value())
    return;
  switch (f.type) {
    case FT_INT:
      gd->set_int(f.hash, value);
      break;
    case FT_BOOL:
      (void)gd->set_bool(f.hash, value != 0);
      break;
    case FT_ENUM:
      (void)gd->set_enum(f.hash, static_cast<u32>(value));
      break;
    default:
      break;
  }
}

void set_int(u32 hash, i32 value) noexcept {
  if (const auto gd = game::active_gamedata(); gd.has_value())
    gd->set_int(hash, value);
}

void set_bool(u32 hash, bool value) noexcept {
  if (const auto gd = game::active_gamedata(); gd.has_value())
    (void)gd->set_bool(hash, value);
}

std::optional<bool> get_bool(u32 hash) noexcept {
  const auto gd = game::active_gamedata();
  return gd.has_value() ? gd->get_bool(hash) : std::nullopt;
}

std::optional<u32> get_enum(u32 hash) noexcept {
  const auto gd = game::active_gamedata();
  return gd.has_value() ? gd->get_enum(hash) : std::nullopt;
}

// Sets an item's IsGet flag (0: it has none).
void mark_acquired(u32 is_get) noexcept {
  if (is_get)
    set_bool(is_get, true);
}

i32 int_or_unknown(u32 hash) noexcept {
  const auto gd = game::active_gamedata();
  return gd.has_value() ? gd->get_int(hash).value_or(kUnknown) : kUnknown;
}

u32 prefixed_hash(std::string_view prefix, std::string_view item, std::string_view suffix) noexcept {
  FixedString<160> name(prefix);
  name.cat(item, suffix);
  return murmur3(name.view());
}

u32 stock_hash(std::string_view item) noexcept {
  return prefixed_hash("PouchData.", item, ".StockNum");
}
u32 is_get_hash(std::string_view item) noexcept { return prefixed_hash("IsGet.", item, ""); }

// --- queued pouch work (one game call a frame, as the game's own event nodes) -----------------

enum class JobKind : u8 { Gear = 2, Unequip, Refresh, Upgrade, Ocarina, Equip, Containers = 0x20 };

app::JobKey job_key(JobKind kind, u32 n) noexcept { return app::make_job_key(std::to_underlying(kind), n); }

constexpr i32 kEquipSlotOcarina = 0xD;  // EquipOcarina

const char* job_item(const app::JobState& st, usize arg) noexcept {
  return reinterpret_cast<const char*>(static_cast<uptr>(st.args[arg]));
}

u64 job_arg(const char* item) noexcept { return static_cast<u64>(reinterpret_cast<uptr>(item)); }

app::JobStatus job_refresh(app::JobState& st) noexcept {
  (void)game::ui_refresh_now(static_cast<u32>(st.args[0]));
  return app::JobStatus::Done;
}

void refresh_screen(u32 vtable_off) noexcept {
  (void)app::job_queue().submit(job_key(JobKind::Refresh, vtable_off), job_refresh, {vtable_off, 0, 0, 0});
}

void refresh_hud_screen() noexcept {
  if (const auto& env = game::active_env(); env)
    refresh_screen(env.build->vt_hud);
}

// The pouch and PlayerStatus.Equip* are only data: Link's usable gear is created by the game's
// EquipSlot(component, slot) and taken off by the full re-apply once the slot is empty. Only
// ocarinas use this. Steps: 0 change the data, 1 create / take off the gear, 2 tidy up and
// redraw the HUD. args: item, remove.
app::JobStatus job_gear(app::JobState& st) noexcept {
  const char* item = job_item(st, 0);
  const bool remove = st.args[1] != 0;
  const auto gd = game::active_gamedata();
  switch (st.step) {
    case 0: {
      if (gd.has_value()) {
        const auto equipped = gd->get_str(GD_STR_OCARINA);
        if (!remove)
          (void)gd->set_str(GD_STR_OCARINA, item);
        else if (equipped.has_value() && equipped->view() == std::string_view(item))
          (void)gd->set_str(GD_STR_OCARINA, "");
      }
      if (remove)
        (void)game::pouch_remove_now(item);
      else
        (void)game::pouch_add_now(item, false);
      return app::JobStatus::Continue;
    }
    case 1:
      if (remove) {
        const uptr owner = game::link_equip_owner();
        if (!owner) {
          platform::log_printf("%s: owner of Link's equipment not found", item);
          return app::JobStatus::Done;
        }
        game::equip_all_now(owner);
      } else {
        const uptr component = game::link_equip_component();
        if (!component) {
          platform::log_printf("%s: Link's equipment component not found", item);
          return app::JobStatus::Done;
        }
        game::equip_slot_now(component, kEquipSlotOcarina);
      }
      return app::JobStatus::Continue;
    default:
      if (remove)
        set_bool(is_get_hash(item), false);
      (void)game::hud_refresh_now();
      platform::log_printf("%s %s: done", remove ? "remove" : "give", item);
      return app::JobStatus::Done;
  }
}

void pouch_gear(const char* item, bool remove) noexcept {
  (void)app::job_queue().submit(job_key(JobKind::Gear, murmur3(item)), job_gear,
                                {job_arg(item), remove ? 1u : 0u, 0, 0});
}

// --- the ocarina choice ---------------------------------------------------------------------------

enum : i32 { kOcarinaNone, kOcarinaFairy, kOcarinaTime };
constexpr std::array<const char*, 3> kOcarinaItems = {nullptr, "Item_Ocarina_Fairy",
                                                      "Item_Ocarina_Time"};
constexpr std::array<std::string_view, 3> kOcarinaNames = {"none", "fairy ocarina",
                                                           "ocarina of time"};
constinit i32 g_ocarina_wanted = 0;

bool ocarina_busy() noexcept {
  const auto& q = app::job_queue();
  return q.is_pending(job_key(JobKind::Ocarina, 0)) ||
         q.is_pending(job_key(JobKind::Gear, murmur3(kOcarinaItems[kOcarinaFairy]))) ||
         q.is_pending(job_key(JobKind::Gear, murmur3(kOcarinaItems[kOcarinaTime])));
}

i32 pouch_ocarina() noexcept {
  if (ocarina_busy())
    return g_ocarina_wanted;
  if (game::pouch_stock(kOcarinaItems[kOcarinaTime]) > 0)
    return kOcarinaTime;
  return game::pouch_stock(kOcarinaItems[kOcarinaFairy]) > 0 ? kOcarinaFairy : kOcarinaNone;
}

// Decided when it runs (not when chosen), so it starts from what Link holds by then: it queues
// the removal of the other ocarina and then the give, each the full gear sequence.
app::JobStatus job_ocarina(app::JobState& st) noexcept {
  const i32 wanted = static_cast<i32>(st.args[0]);
  for (i32 o = kOcarinaFairy; o <= kOcarinaTime; ++o) {
    if (o != wanted && game::pouch_stock(kOcarinaItems[static_cast<usize>(o)]) > 0)
      pouch_gear(kOcarinaItems[static_cast<usize>(o)], true);
  }
  if (wanted && game::pouch_stock(kOcarinaItems[static_cast<usize>(wanted)]) <= 0)
    pouch_gear(kOcarinaItems[static_cast<usize>(wanted)], false);
  return app::JobStatus::Done;
}

void set_ocarina(i32 choice) noexcept {
  if (choice < kOcarinaNone || choice > kOcarinaTime)
    return;
  // The D-pad (where the ocarina goes) only exists once the Navi tutorial has been seen.
  if (choice > 0)
    set_bool(data_action_guide_navi, true);
  g_ocarina_wanted = choice;
  (void)app::job_queue().submit(job_key(JobKind::Ocarina, 0), job_ocarina,
                                {static_cast<u64>(choice), 0, 0, 0});
}

// --- taking worn gear off -----------------------------------------------------------------------

// Steps: 0 empty the slot and re-apply Link's gear, 1 redraw the HUD. args: slot, item.
app::JobStatus job_unequip(app::JobState& st) noexcept {
  const u32 slot = static_cast<u32>(st.args[0]);
  const char* item = job_item(st, 1);
  if (st.step == 0) {
    const auto gd = game::active_gamedata();
    const auto worn = gd.has_value() ? gd->get_str(slot) : std::nullopt;
    if (!worn.has_value() || worn->view() != std::string_view(item))
      return app::JobStatus::Done;
    (void)gd->set_str(slot, "");
    const uptr owner = game::link_equip_owner();
    if (!owner)
      return app::JobStatus::Done;
    game::equip_all_now(owner);
    return app::JobStatus::Continue;
  }
  (void)game::hud_refresh_now();
  return app::JobStatus::Done;
}

void pouch_unequip(u32 str_slot, const char* item) noexcept {
  (void)app::job_queue().submit(job_key(JobKind::Unequip, murmur3(item)), job_unequip,
                                {str_slot, job_arg(item), 0, 0});
}

// --- item buttons -------------------------------------------------------------------------------

// The item wheel keeps its own copy of the buttons and writes it back when it closes, so a clear
// is repeated for a while.
constexpr u32 kButtonWatchFrames = 120 * kGameFps;
struct ButtonWatch {
  u32 choice = 0;  // murmur3 of the choice to keep off the buttons; 0 = unused
  u32 until = 0;   // game frame counter
};
constinit std::array<ButtonWatch, 8> g_button_watch{};

void pouch_clear_buttons(const char* choice) noexcept {
  const u32 hash = murmur3(choice);
  isize free_slot = -1;  // the watch for this choice if there is one, else the first unused one
  for (usize i = 0; i < g_button_watch.size(); ++i) {
    if (g_button_watch[i].choice == hash)
      free_slot = static_cast<isize>(i);
    else if (!g_button_watch[i].choice && free_slot < 0)
      free_slot = static_cast<isize>(i);
  }
  if (free_slot >= 0) {
    g_button_watch[static_cast<usize>(free_slot)] = {hash,
                                                     game::frame_counter() + kButtonWatchFrames};
  }
}

void pouch_clear_buttons_cancel(const char* choice) noexcept {
  const u32 hash = murmur3(choice);
  for (auto& w : g_button_watch) {
    if (w.choice == hash)
      w.choice = 0;
  }
}

void pouch_frame() noexcept {
  const u32 now = game::frame_counter();
  constexpr u32 kEmpty = "Empty"_mmh3;
  bool changed = false;
  for (auto& w : g_button_watch) {
    if (!w.choice)
      continue;
    if (static_cast<i32>(now - w.until) > 0) {
      w.choice = 0;
      continue;
    }
    for (const u32 slot : game::kButtonSlotHashes) {
      if (get_enum(slot) == w.choice) {
        if (const auto gd = game::active_gamedata(); gd.has_value())
          (void)gd->set_enum(slot, kEmpty);
        changed = true;
      }
    }
  }
  if (changed)
    refresh_hud_screen();
}

// Every item button holding one of `old_items` (their button names' hashes) gets `replacement`.
// True if any did.
bool replace_on_item_buttons(std::span<const u32> old_items, u32 replacement) noexcept {
  bool changed = false;
  for (const u32 slot : game::kButtonSlotHashes) {
    for (const u32 old : old_items) {
      if (get_enum(slot) == old) {
        if (const auto gd = game::active_gamedata(); gd.has_value())
          (void)gd->set_enum(slot, replacement);
        changed = true;
      }
    }
  }
  return changed;
}

// --- upgrades -------------------------------------------------------------------------------------

constexpr usize kUpgradeCount = static_cast<usize>(game::UpgradeKind::Count);
constinit std::array<i32, kUpgradeCount> g_pending_level{};

app::JobKey upgrade_key(game::UpgradeKind u) noexcept {
  return job_key(JobKind::Upgrade, std::to_underlying(u));
}

// The level last asked for if still queued, else the pouch's.
i32 upgrade_now(game::UpgradeKind u) noexcept {
  if (app::job_queue().is_pending(upgrade_key(u)))
    return g_pending_level[std::to_underlying(u)];
  return game::upgrade_level(u);
}

// Removes the upgrade's other items, then adds the missing ones, one per frame; then writes the
// capacity and redraws the HUD. args: upgrade, level, the item counter (two passes: remove, add).
app::JobStatus job_upgrade(app::JobState& st) noexcept {
  const auto upgrade = static_cast<game::UpgradeKind>(st.args[0]);
  const usize level = static_cast<usize>(st.args[1]);
  const auto& def = game::kUpgrades[std::to_underlying(upgrade)];
  std::array<std::string_view, 8> items{};
  const usize n_items = game::upgrade_pouch_items(upgrade, items);
  while (st.args[2] < 2 * n_items) {
    const usize k = static_cast<usize>(st.args[2]++);
    const bool removing_pass = k < n_items;
    const std::string_view item = items[k % n_items];
    const bool wanted = game::upgrade_level_has(upgrade, level, item);
    const i32 stock = game::pouch_stock(item);
    if (removing_pass && !wanted && stock > 0) {
      (void)game::pouch_remove_now(item);
      set_bool(is_get_hash(item), false);
      return app::JobStatus::Continue;
    }
    if (!removing_pass && wanted && stock == 0) {
      (void)game::pouch_add_now(item, false);
      return app::JobStatus::Continue;
    }
  }
  if (def.capacity_hash)
    set_int(def.capacity_hash, def.capacity[level]);
  (void)game::hud_refresh_now();
  platform::log_printf("%.*s = %.*s", static_cast<int>(def.name.size()), def.name.data(),
                       static_cast<int>(def.level_names[level].size()),
                       def.level_names[level].data());
  return app::JobStatus::Done;
}

void upgrade_set(game::UpgradeKind u, i32 level) noexcept {
  const usize idx = std::to_underlying(u);
  if (idx >= kUpgradeCount || level < 0 || level >= static_cast<i32>(game::kUpgrades[idx].n_levels))
    return;
  g_pending_level[idx] = level;
  (void)app::job_queue().submit(upgrade_key(u), job_upgrade,
                                {static_cast<u64>(idx), static_cast<u64>(level), 0, 0});
}

// Link/Abilities/Strength (None, Low, Middle, High): the best of the bracelet and the gauntlets.
void write_strength(i32 bracelet, i32 gauntlets) noexcept {
  const i32 strength = gauntlets > 0 ? 1 + gauntlets : (bracelet > 0 ? 1 : 0);
  if (const auto gd = game::active_gamedata(); gd.has_value())
    (void)gd->set_enum(data_strength.hash, data_strength_values[strength]);
}

void set_upgrade(game::UpgradeKind u, i32 level) noexcept {
  upgrade_set(u, level);
  // the ability fields the game's own upgrades write (level < 3: within the data tables)
  if (u == game::UpgradeKind::Gauntlets && level < 3) {
    write_strength(upgrade_now(game::UpgradeKind::Bracelet), level);
  } else if (u == game::UpgradeKind::Scale && level < 3 && level >= 0) {
    if (const auto gd = game::active_gamedata(); gd.has_value())
      (void)gd->set_float(data_diving_depth.hash, data_scale_depths[level]);
  }
}

// --- number rows ----------------------------------------------------------------------------------

// A number row reads and writes the game through get / set (kUnknown when it can't); its maximum
// (nullptr: none) and the text it's shown as (nullptr: the number) follow the game.
struct NumberRow {
  i32 (*get)(const void* data) noexcept = nullptr;
  void (*set)(const void* data, i32 value) noexcept = nullptr;
  i32 (*max)(const void* data) noexcept = nullptr;  // nullptr: no maximum
  void (*fill)(const void* data) noexcept = nullptr;
  void (*text)(i32 value, StringSink& out) noexcept = nullptr;  // nullptr: the number
  const void* data = nullptr;
  i32 min = 0;
};

constinit FixedVec<NumberRow, 32> g_numbers{};

app::MenuBuilder& add_number(app::MenuBuilder& m, std::string_view label, const NumberRow& spec) noexcept {
  if (!g_numbers.push_back(spec))
    return m;
  const NumberRow* r = &g_numbers.back();
  app::SmallFn<i32(), 16> max{};
  if (r->max)
    max = [r]() noexcept { return r->max(r->data); };
  app::SmallAction<16> fill{};
  if (r->fill)
    fill = [r]() noexcept { r->fill(r->data); };
  m.number(
      label, [r]() noexcept { return r->get(r->data); },
      [r](i32 value) noexcept { r->set(r->data, value); }, r->min, max, fill);
  if (r->text)
    m.number_format(r->text);
  return m;
}

// --- pictures -------------------------------------------------------------------------------------

struct LabelPic {
  std::string_view label;
  GamePic pic;
};

constexpr auto kItemPictures = std::to_array<LabelPic>({
    {"energy", GamePic::Heart},
    {"rupees", GamePic::Rupee},
    {"magic", GamePic::PotionGreen},
    {"magic meter", GamePic::Magic},
    {"deku sticks", GamePic::Stick},
    {"deku nuts", GamePic::Nut},
    {"deku seeds", GamePic::Seed},
    {"bombs", GamePic::Bomb},
    {"arrows", GamePic::Arrow},
    {"bombchus", GamePic::Bombchu},
    {"magic beans", GamePic::Bean},
    {"boomerang", GamePic::Boomerang},
    {"fairy slingshot", GamePic::Slingshot},
    {"fairy bow", GamePic::Bow},
    {"megaton hammer", GamePic::Hammer},
    {"fire arrow", GamePic::ArrowFire},
    {"ice arrow", GamePic::ArrowIce},
    {"light arrow", GamePic::ArrowLight},
    {"hookshot", GamePic::Hookshot},
    {"din's fire", GamePic::Din},
    {"farore's wind", GamePic::Farore},
    {"nayru's love", GamePic::Nayru},
    {"ocarina", GamePic::OcarinaTime},
    {"fairy ocarina", GamePic::OcarinaFairy},
    {"ocarina of time", GamePic::OcarinaTime},
    {"bottle a", GamePic::Bottle},
    {"bottle b", GamePic::Bottle},
    {"bottle c", GamePic::Bottle},
    {"bottle d", GamePic::Bottle},
    {"bottle e", GamePic::Bottle},
    {"kokiri sword", GamePic::SwordKokiri},
    {"master sword", GamePic::SwordMaster},
    {"big sword", GamePic::SwordGiant},
    {"deku shield", GamePic::ShieldDeku},
    {"hylian shield", GamePic::ShieldHylian},
    {"mirror shield", GamePic::ShieldMirror},
    {"goron tunic", GamePic::TunicGoron},
    {"zora tunic", GamePic::TunicZora},
    {"iron boots", GamePic::BootsIron},
    {"hover boots", GamePic::BootsHover},
    {"lenses of truth", GamePic::Lens},
    {"echo gem", GamePic::Agony},
    {"gerudo card", GamePic::GerudoCard},
    {"double defense", GamePic::Defense},
    {"goron's bracelet", GamePic::Bracelet},
    {"gauntlets", GamePic::Gauntlets},
    {"scale", GamePic::Scale},
    {"skulltulas", GamePic::Skulltula},
    {"deku stick bag", GamePic::StickBag},
    {"deku nut bag", GamePic::NutBag},
    {"deku seed bag", GamePic::BulletBag},
    {"bomb bag", GamePic::BombBag},
    {"quiver", GamePic::Quiver},
    {"wallet", GamePic::Wallet},
    {"business scrub seed", GamePic::ScrubSeed},
    {"business scrub seeds", GamePic::ScrubSeed},
    {"mask slot", GamePic::MaskKeaton},
    {"amiibo mask", GamePic::MaskFairyKid},
    {"child trade item", GamePic::WeirdEgg},
    {"adult trade item", GamePic::PocketEgg},
});

// The game's picture of the row just added, by its label (the game's style).
app::MenuBuilder& picture(app::MenuBuilder& m, std::string_view label) noexcept {
  for (const auto& lp : kItemPictures) {
    if (!lp.label.empty() && lp.label == label)
      return m.icon(lp.pic);
  }
  return m;
}

// The options whose picture is the chosen item's ("none" shows the first, or nothing where it is
// GamePic::None).
constexpr std::array<GamePic, 3> kOcarinaPictures = {GamePic::OcarinaFairy, GamePic::OcarinaFairy,
                                                     GamePic::OcarinaTime};
constexpr std::array<GamePic, 3> kHookshotPictures = {GamePic::Hookshot, GamePic::Hookshot,
                                                      GamePic::Longshot};
constexpr std::array<GamePic, 4> kBigSwordPictures = {GamePic::SwordGiant, GamePic::SwordGiant,
                                                      GamePic::SwordBroken, GamePic::SwordBiggoron};
constexpr std::array<GamePic, 3> kGauntletPictures = {GamePic::Gauntlets, GamePic::Gauntlets,
                                                      GamePic::GauntletsGold};
constexpr std::array<GamePic, 3> kScalePictures = {GamePic::Scale, GamePic::Scale,
                                                   GamePic::ScaleGold};
constexpr std::array<GamePic, 3> kMagicPictures = {GamePic::Magic, GamePic::Magic,
                                                   GamePic::MagicDouble};
// data_masks' and data_amiibo_masks' order
constexpr std::array<GamePic, 9> kMaskPictures = {
    GamePic::None,      GamePic::MaskKeaton, GamePic::MaskSkull,  GamePic::MaskSpooky,
    GamePic::MaskBunny, GamePic::MaskGoron,  GamePic::MaskZora,   GamePic::MaskGerudo,
    GamePic::MaskTruth};
constexpr std::array<GamePic, 3> kAmiiboMaskPictures = {GamePic::None, GamePic::MaskFairyKid,
                                                        GamePic::MaskPrincess};

struct ItemPic {
  std::string_view item;
  GamePic pic;
};
constexpr std::array<ItemPic, 14> kTradeItemPictures = {{
    {"Item_WeirdEgg", GamePic::WeirdEgg},
    {"Item_AlarmCucco", GamePic::Cucco},
    {"Item_ZeldaLetter", GamePic::ZeldaLetter},
    {"Item_PocketEgg", GamePic::PocketEgg},
    {"Item_PocketCucco", GamePic::PocketCucco},
    {"Item_CojiroCucco", GamePic::Cojiro},
    {"Item_OddMushroom", GamePic::OddMushroom},
    {"Item_OddPowder", GamePic::OddPotion},
    {"Item_PoacherSaw", GamePic::PoacherSaw},
    {"Item_BrokenSword", GamePic::BrokenSword},
    {"Item_Prescription", GamePic::Prescription},
    {"Item_EyeballFrog", GamePic::EyeballFrog},
    {"Item_EyeDrop", GamePic::EyeDrops},
    {"Item_ClaimCheck", GamePic::ClaimCheck},
}};

constexpr std::array<LabelPic, 13> kBottleContentPictures = {{
    {"empty", GamePic::Bottle},
    {"red potion", GamePic::BottleRedPotion},
    {"green potion", GamePic::PotionGreen},
    {"blue potion", GamePic::BottleBluePotion},
    {"blue fire", GamePic::BottleBlueFire},
    {"fish", GamePic::BottleFish},
    {"letter", GamePic::BottleLetter},
    {"big poe", GamePic::BottleBigPoe},
    {"poe", GamePic::BottlePoe},
    {"bug", GamePic::BottleBug},
    {"fairy", GamePic::BottleFairy},
    {"max milk", GamePic::BottleMilk},
    {"half milk", GamePic::BottleHalfMilk},
}};

// --- inventory: owned items and gear --------------------------------------------------------------

bool get_owned(const inv_item_t* item) noexcept {
  const auto v = field_get(item->owned);
  return v.has_value() && *v > 0;
}

// Ticked: owned + acquired (the item screen needs both). Unticked: also taken off Link if he wears
// it, and off the item buttons.
void set_owned(const inv_item_t* item, bool on) noexcept {
  field_set(item->owned, on ? 1 : 0);
  if (on) {
    mark_acquired(item->acquired);
    if (item->button)
      pouch_clear_buttons_cancel(item->button);
  } else {
    if (item->worn_slot)
      pouch_unequip(item->worn_slot, item->worn_item);
    if (item->button)
      pouch_clear_buttons(item->button);
  }
}

// The business scrub seed: one in the pouch, StockNum 1 and IsGet, as a trade item.
constexpr std::string_view kScrubSeed = "Item_ScrubBusinessSeed";

// The Stone of Agony is a pouch item here, Item_AgonyStone, held like the lens: its pouch stock
// and IsGet (the "Stone of Agony equipped" flag did nothing).
const inv_item_t* agony_stone() noexcept {
  static constexpr inv_item_t kAgony = {{}, IK_OWNED, {0xF3B14CE2u, FT_INT}, 0xDD587ED8u, {}, 0, {}};
  return &kAgony;
}

// Trade slots and masks: one item at a time; trading switches an item button holding the old one.
// Choice 0 is "none".
constexpr usize kMaxChoices = 16;
struct TradeSlot {
  const pouch_one_t* items = nullptr;
  i32 n = 0;
  std::array<std::string_view, kMaxChoices> names{};
  std::array<GamePic, kMaxChoices> pictures{};
};
enum : usize { kSlotChildTrade, kSlotAdultTrade, kSlotMasks, kSlotAmiibo, kSlotCount };
constinit std::array<TradeSlot, kSlotCount> g_slots{};

i32 get_trade(const TradeSlot* s) noexcept {
  for (i32 i = 0; i < s->n; ++i) {
    if (int_or_unknown(stock_hash(s->items[i].item)) > 0)
      return i + 1;
  }
  return 0;
}

void set_trade(const TradeSlot* s, i32 choice) noexcept {
  FixedVec<u32, kMaxChoices> old_buttons{};
  for (i32 i = 0; i < s->n; ++i) {
    const pouch_one_t& it = s->items[i];
    const i32 stock = int_or_unknown(stock_hash(it.item));
    if (i + 1 != choice && stock != kUnknown && stock > 0) {
      set_int(stock_hash(it.item), 0);
      set_bool(is_get_hash(it.item), false);
      if (it.button && !old_buttons.full())
        old_buttons.push_back(murmur3(std::string_view(it.button)));
    }
  }
  const pouch_one_t* chosen = choice > 0 && choice <= s->n ? &s->items[choice - 1] : nullptr;
  if (chosen) {
    set_int(stock_hash(chosen->item), 1);
    set_bool(is_get_hash(chosen->item), true);
  }
  const u32 replacement =
      murmur3(chosen && chosen->button ? std::string_view(chosen->button) : "Empty");
  if (!old_buttons.empty() && replace_on_item_buttons(old_buttons, replacement))
    refresh_hud_screen();
}

// Owned items that are one choice (hookshot / longshot, the big swords). One that goes is also
// taken off Link if he wears it.
struct ItemGroup {
  std::array<const inv_item_t*, 3> items{};
  i32 n = 0;
};
constinit ItemGroup g_hookshots{};
constinit ItemGroup g_big_swords{};
constexpr std::array<std::string_view, 3> kHookshotNames = {"none", "hookshot", "longshot"};
constexpr std::array<std::string_view, 4> kBigSwordNames = {"none", "giant's knife",
                                                            "broken giant's knife",
                                                            "biggoron's sword"};

i32 get_owned_group(const ItemGroup* g) noexcept {
  for (i32 i = g->n - 1; i >= 0; --i) {  // the best one held
    if (get_owned(g->items[static_cast<usize>(i)]))
      return i + 1;
  }
  return 0;
}

void set_owned_group(const ItemGroup* g, i32 choice) noexcept {
  const inv_item_t* chosen = choice > 0 && choice <= g->n ? g->items[static_cast<usize>(choice - 1)]
                                                          : nullptr;
  const u32 replacement =
      murmur3(chosen && chosen->button ? std::string_view(chosen->button) : "Empty");
  bool changed = false;
  for (i32 i = 0; i < g->n; ++i) {
    const inv_item_t* item = g->items[static_cast<usize>(i)];
    const bool had = get_owned(item);
    field_set(item->owned, item == chosen ? 1 : 0);
    if (item == chosen) {
      mark_acquired(item->acquired);
      if (item->button)
        pouch_clear_buttons_cancel(item->button);
      continue;
    }
    if (had && item->worn_slot)
      pouch_unequip(item->worn_slot, item->worn_item);
    if (had && item->button) {
      // an item button holding the old one gets the new one (or nothing), as with trade items
      pouch_clear_buttons_cancel(item->button);
      const u32 old_button = murmur3(std::string_view(item->button));
      if (replace_on_item_buttons({&old_button, 1}, replacement))
        changed = true;
    }
  }
  if (changed)
    refresh_hud_screen();
}

// --- bottles ----------------------------------------------------------------------------------------

constinit std::array<std::string_view, kMaxChoices> g_bottle_choices{};
constinit std::array<GamePic, kMaxChoices> g_bottle_pictures{};

i32 get_bottle(usize b) noexcept {
  const bottle_t& bottle = data_bottles[b];
  const auto owned = field_get(bottle.own);
  if (!owned.has_value())
    return -1;
  if (!*owned)
    return 0;
  const auto contents = get_enum(bottle.contents);
  if (!contents.has_value())
    return -1;
  for (const auto [i, value] : std::views::enumerate(game::data::bottle_values())) {
    if (value == *contents)
      return static_cast<i32>(i) + 1;
  }
  return -1;
}

void set_bottle(usize b, i32 choice) noexcept {
  const bottle_t& bottle = data_bottles[b];
  field_set(bottle.own, choice ? 1 : 0);
  set_bool(bottle.available, choice != 0);
  if (choice) {
    if (const auto gd = game::active_gamedata(); gd.has_value())
      (void)gd->set_enum(bottle.contents, data_bottle_values[choice - 1]);
    mark_acquired(data_acquired_bottle);
    mark_acquired(data_bottle_acquired[choice - 1]);
  }
}

// --- flags --------------------------------------------------------------------------------------

bool get_flag(const flag_t* flag) noexcept {
  const auto v = field_get(flag->f[0]);
  return v.has_value() && *v;
}

// Ticked or not, every field of the flag; its IsGet only when ticked; `refresh`: a screen to
// redraw afterwards.
void set_flag(const flag_t* flag, bool on, u32 refresh) noexcept {
  for (const field_t& f : flag->f) {
    if (f.type != FT_NONE)
      field_set(f, on ? 1 : 0);
  }
  if (on)
    mark_acquired(flag->acquired);
  if (refresh)
    refresh_screen(refresh);
}

app::MenuBuilder& add_flag(app::MenuBuilder& m, const flag_t* flag, u32 refresh = 0) noexcept {
  if (refresh) {
    struct Bound {
      const flag_t* flag;
      u32 refresh;
    };
    const Bound b{flag, refresh};
    return m.check(flag->label, [b]() noexcept { return get_flag(b.flag); },
                   [b](bool on) noexcept { set_flag(b.flag, on, b.refresh); });
  }
  return m.check(flag->label, [flag]() noexcept { return get_flag(flag); },
                 [flag](bool on) noexcept { set_flag(flag, on, 0); });
}

// --- numbers ----------------------------------------------------------------------------------------

constexpr i32 kQuartersPerHeart = 4;

i32 get_health(const void*) noexcept {
  const auto hp = game::link_health();
  return hp.has_value() ? hp->cur.read().value_or(kUnknown) : kUnknown;
}

i32 max_health(const void*) noexcept {
  const auto hp = game::link_health();
  return hp.has_value() ? hp->max.read().value_or(kUnknown) : kUnknown;
}

void set_health(const void*, i32 value) noexcept {
  if (const auto hp = game::link_health(); hp.has_value())
    (void)hp->cur.write(value);
}

void fill_health(const void*) noexcept {
  const auto hp = game::link_health();
  if (!hp.has_value())
    return;
  const auto mx = hp->max.read();
  if (!mx.has_value())
    return;
  (void)hp->cur.write(*mx);
  render::post_notice("health refilled");
}

void hearts_text(i32 quarters, StringSink& out) noexcept {
  static constexpr std::array<std::string_view, 4> kFractions = {"", ".25", ".5", ".75"};
  out.cat(quarters / kQuartersPerHeart, kFractions[static_cast<usize>(quarters & 3)]);
}

// Heart containers: Link's max health (his status object), the save fields (max, and current
// health when it's above the new max), then the HUD redrawn. Held for a second in case the game
// puts its own values back, which is logged.
constexpr i32 kMaxContainers = 20;
constexpr u32 kHoldFrames = 30;
constexpr u32 kLogFrames = 4;  // frames on which the game's values are logged if they differ
constexpr u32 kHudFrame = 2;   // the frame (counting from Link found) the HUD is first redrawn
constexpr u32 kMaxHeartsField = 0xFBE01DA1u;  // save field, quarter hearts
constexpr u32 kLifeField = 0x31AB5580u;       // PlayerStatus.Life, quarter hearts
constexpr app::JobKey kContainersJob = app::make_job_key(std::to_underlying(JobKind::Containers), 0);
constinit i32 g_pending_containers = 0;

void log_health_object(const char* what, uptr value) noexcept {
  const auto& env = game::active_env();
  std::array<u32, 6> w{};
  for (usize i = 0; env && i < w.size(); ++i)
    w[i] = env.mem->read<u32>(value - 8 + i * 4).value_or(0);
  platform::log_printf("hearts: %s object %#lx: %08x %08x | %08x %08x %08x %08x", what,
                       static_cast<unsigned long>(value - 8), w[0], w[1], w[2], w[3], w[4], w[5]);
}

// args[0]: target in quarter hearts; args[1]: frames Link was found on.
app::JobStatus job_containers(app::JobState& st) noexcept {
  const i32 target = static_cast<i32>(st.args[0]);
  const auto hp = game::link_health();
  std::optional<i32> cur, mx;
  if (hp.has_value()) {
    if (const auto v = hp->cur.read(); v.has_value())
      cur = *v;
    if (const auto v = hp->max.read(); v.has_value())
      mx = *v;
  }
  if (!cur.has_value() || !mx.has_value()) {
    if (st.step == 0)
      platform::log_printf("hearts: Link's health not found; will keep trying for a second");
    return st.step > kHoldFrames ? app::JobStatus::Done : app::JobStatus::Continue;
  }
  const auto gd = game::active_gamedata();
  const auto field_read = gd.has_value() ? gd->get_int(kMaxHeartsField) : std::nullopt;
  const auto life_read = gd.has_value() ? gd->get_int(kLifeField) : std::nullopt;
  const bool have_field = field_read.has_value();
  const bool have_life = life_read.has_value();
  const i32 field = have_field ? *field_read : -1;
  const i32 life = have_life ? *life_read : -1;
  if (st.args[1] == 0) {  // the first frame Link is found
    log_health_object("current", hp->cur.addr());
    log_health_object("max", hp->max.addr());
    platform::log_printf("hearts: containers %d -> %d (save field %d), health %d (save field %d)",
                         *mx / kQuartersPerHeart, target / kQuartersPerHeart, field, *cur, life);
  } else if ((*mx != target || *cur > target || (have_field && field != target) ||
              (have_life && life > target)) &&
             st.args[1] < kLogFrames) {
    platform::log_printf(
        "hearts: frame %u: the game has max %d, field %d, health %d, field %d (we set %d)",
        st.step, *mx, field, *cur, life, target);
  }
  ++st.args[1];
  // written directly (value and its copy), not through the game's SetInt queue: queued sets
  // while scrolling left an earlier value behind
  (void)hp->max.write(target);
  if (*cur > target)
    (void)hp->cur.write(target);
  if (gd.has_value() && (!have_field || field != target))
    (void)gd->poke_int(kMaxHeartsField, target);
  if (gd.has_value() && have_life && life > target)
    (void)gd->poke_int(kLifeField, target);
  if (st.args[1] == kHudFrame || st.step == kHoldFrames)
    (void)game::hud_refresh_now();
  return st.step >= kHoldFrames ? app::JobStatus::Done : app::JobStatus::Continue;
}

i32 get_containers(const void*) noexcept {
  if (app::job_queue().is_pending(kContainersJob))
    return g_pending_containers;
  const i32 mx = max_health(nullptr);
  return mx != kUnknown ? mx / kQuartersPerHeart : kUnknown;
}

i32 max_containers(const void*) noexcept { return kMaxContainers; }

void set_containers(const void*, i32 containers) noexcept {
  containers = std::max(containers, 1);
  g_pending_containers = containers;
  (void)app::job_queue().submit(kContainersJob, job_containers,
                                {static_cast<u64>(containers * kQuartersPerHeart), 0, 0, 0});
}

i32 get_rupees(const void*) noexcept { return int_or_unknown(game::field::kRupees); }
i32 max_rupees(const void*) noexcept { return int_or_unknown(game::field::kWalletCap); }
void set_rupees(const void*, i32 value) noexcept { set_int(game::field::kRupees, value); }
void fill_rupees(const void*) noexcept {
  const i32 cap = max_rupees(nullptr);
  if (cap != kUnknown) {
    set_int(game::field::kRupees, cap);
    render::post_notice("wallet filled");
  }
}

i32 get_ammo(const void* d) noexcept {
  return int_or_unknown(static_cast<const ammo_t*>(d)->count);
}
i32 max_ammo(const void* d) noexcept {
  const auto* a = static_cast<const ammo_t*>(d);
  return a->cap ? int_or_unknown(a->cap) : a->fixed;
}
void set_ammo(const void* d, i32 value) noexcept {
  const auto* a = static_cast<const ammo_t*>(d);
  set_int(a->count, value);
  if (value > 0)
    mark_acquired(a->acquired);
}
void fill_ammo(const void* d) noexcept {
  const i32 cap = max_ammo(d);
  if (cap != kUnknown)
    set_ammo(d, cap);
}

// d: the number_t; max: data2
i32 get_number(const void* d) noexcept {
  return int_or_unknown(static_cast<const number_t*>(d)->hash);
}
void set_number(const void* d, i32 value) noexcept {
  set_int(static_cast<const number_t*>(d)->hash, value);
}
i32 max_small_keys(const void*) noexcept { return 9; }
i32 max_skulltulas(const void*) noexcept { return 100; }

// The tokens' count, and (any at all) that they were got: without IsGet the collection screen
// shows the slot empty, whatever the count.
void set_skulltulas(const void* d, i32 value) noexcept {
  set_number(d, value);
  if (value > 0)
    mark_acquired("IsGet.Item_Token_Gold"_mmh3);
}

void magic_set(i32 value) noexcept {
  if (auto meter = game::link_magic_meter(); meter.valid())
    (void)meter.write(value);
  set_int(game::field::kMagic, value);
}
i32 get_magic(const void*) noexcept { return int_or_unknown(game::field::kMagic); }
i32 max_magic(const void*) noexcept { return int_or_unknown(game::field::kMagicCap); }
void set_magic(const void*, i32 value) noexcept { magic_set(value); }
void fill_magic(const void*) noexcept {
  const i32 cap = max_magic(nullptr);
  if (cap != kUnknown && cap > 0)
    magic_set(cap);
}

// --- the menus -------------------------------------------------------------------------------------

// An item by its data label (data_items, then data_gear).
const inv_item_t* find_item(std::string_view label) noexcept {
  for (const inv_item_t& item : game::data::items()) {
    if (std::string_view(item.label) == label)
      return &item;
  }
  for (const inv_item_t& item : game::data::gear()) {
    if (std::string_view(item.label) == label)
      return &item;
  }
  platform::log_printf("menus: no item \"%.*s\"", static_cast<int>(label.size()), label.data());
  return nullptr;
}

app::MenuBuilder& add_choice(app::MenuBuilder& m, std::string_view label,
                             app::SmallFn<i32(), 8> get, app::SmallFn<void(i32), 8> set,
                             std::span<const std::string_view> options) noexcept {
  return m.choice(label, get, set, options).hint(kOptionHint);
}

void add_trade(app::MenuBuilder& m, std::string_view shown, const TradeSlot* s) noexcept {
  add_choice(m, shown, [s]() noexcept { return get_trade(s); },
             [s](i32 c) noexcept { set_trade(s, c); },
             std::span<const std::string_view>(s->names.data(), static_cast<usize>(s->n) + 1))
      .choice_icons(std::span<const GamePic>(s->pictures.data(), static_cast<usize>(s->n) + 1));
  picture(m, shown);
}

// The item with data label `label`, shown as `shown`: a checkbox (acquired / owned), or a switch
// (trade slot, ocarina).
void add_item(app::MenuBuilder& m, std::string_view shown, std::string_view label) noexcept {
  const inv_item_t* item = find_item(label);
  if (!item)
    return;
  switch (item->kind) {
    case IK_ACQUIRED:
      m.check(shown, [item]() noexcept { return get_bool(item->acquired).value_or(false); },
              [item](bool on) noexcept { set_bool(item->acquired, on); });
      break;
    case IK_OWNED:
      m.check(shown, [item]() noexcept { return get_owned(item); },
              [item](bool on) noexcept { set_owned(item, on); });
      break;
    case IK_TRADE_CHILD:
    case IK_TRADE_ADULT:
      add_trade(m, shown,
                &g_slots[item->kind == IK_TRADE_ADULT ? kSlotAdultTrade : kSlotChildTrade]);
      return;
    case IK_OCARINA:
      add_choice(m, shown, []() noexcept { return pouch_ocarina(); },
                 [](i32 c) noexcept { set_ocarina(c); }, kOcarinaNames)
          .choice_icons(kOcarinaPictures);
      break;
    default:
      return;
  }
  picture(m, shown);
}

void add_upgrade(app::MenuBuilder& m, std::string_view label, game::UpgradeKind u) noexcept {
  const auto& def = game::kUpgrades[std::to_underlying(u)];
  add_choice(m, label, [u]() noexcept { return upgrade_now(u); },
             [u](i32 level) noexcept { set_upgrade(u, level); },
             std::span<const std::string_view>(def.level_names.data(), def.n_levels));
  picture(m, label);
  if (u == game::UpgradeKind::Gauntlets)
    m.choice_icons(kGauntletPictures);
  else if (u == game::UpgradeKind::Scale)
    m.choice_icons(kScalePictures);
  else if (u == game::UpgradeKind::Magic)
    m.choice_icons(kMagicPictures);
}

void fill_choice_tables() noexcept {
  const std::array<std::span<const pouch_one_t>, kSlotCount> sources = {
      game::data::trade_child(), game::data::trade_adult(), game::data::masks(), game::data::amiibo_masks()};
  for (usize k = 0; k < kSlotCount; ++k) {
    TradeSlot& s = g_slots[k];
    s.items = sources[k].data();
    s.n = std::min(static_cast<int>(sources[k].size()), static_cast<int>(kMaxChoices) - 1);
    s.names[0] = "none";
    for (i32 i = 0; i < s.n; ++i) {
      s.names[static_cast<usize>(i) + 1] = s.items[i].label;
      const std::string_view item(s.items[i].item);
      if (k == kSlotMasks) {
        s.pictures[static_cast<usize>(i) + 1] =
            static_cast<usize>(i) + 1 < kMaskPictures.size() ? kMaskPictures[static_cast<usize>(i) + 1]
                                                             : GamePic::None;
      } else if (k == kSlotAmiibo) {
        s.pictures[static_cast<usize>(i) + 1] =
            static_cast<usize>(i) + 1 < kAmiiboMaskPictures.size()
                ? kAmiiboMaskPictures[static_cast<usize>(i) + 1]
                : GamePic::None;
      } else {
        for (const auto& tp : kTradeItemPictures) {
          if (tp.item == item)
            s.pictures[static_cast<usize>(i) + 1] = tp.pic;
        }
      }
    }
  }
  g_bottle_choices[0] = "none";
  g_bottle_pictures[0] = GamePic::Bottle;
  for (const auto [i, bottle_name] :
       std::views::enumerate(game::data::bottle_names() | std::views::take(kMaxChoices - 1))) {
    const std::string_view name(bottle_name);
    g_bottle_choices[static_cast<usize>(i) + 1] = name;
    g_bottle_pictures[static_cast<usize>(i) + 1] = GamePic::Bottle;
    for (const auto& bp : kBottleContentPictures) {
      if (bp.label == name)
        g_bottle_pictures[static_cast<usize>(i) + 1] = bp.pic;
    }
  }
}

usize bottle_choice_count() noexcept {
  return std::min(game::data::bottle_names().size() + 1, kMaxChoices);
}

// inventory > items: child, adult and universal items.
void build_items(app::MenuBuilder& items) noexcept {
  items.submenu("child items", [](app::MenuBuilder& m) {
    add_item(m, "deku sticks", "deku sticks");
    add_item(m, "boomerang", "boomerang");
    add_item(m, "fairy slingshot", "fairy slingshot");
    add_item(m, "magic beans", "magic bean");
    add_item(m, "child trade item", "child trade");
    m.back("return");
  });
  items.submenu("adult items", [](app::MenuBuilder& m) {
    add_item(m, "fairy bow", "fairy bow");
    add_item(m, "megaton hammer", "hammer");
    add_item(m, "fire arrow", "arrow fire");
    add_item(m, "ice arrow", "arrow ice");
    add_item(m, "light arrow", "arrow light");
    g_hookshots.items = {find_item("hookshot"), find_item("longshot"), nullptr};
    g_hookshots.n = g_hookshots.items[1] ? 2 : 1;
    if (g_hookshots.items[0]) {
      add_choice(m, "hookshot", []() noexcept { return get_owned_group(&g_hookshots); },
                 [](i32 c) noexcept { set_owned_group(&g_hookshots, c); }, kHookshotNames)
          .choice_icons(kHookshotPictures);
      picture(m, "hookshot");
    }
    add_item(m, "adult trade item", "adult trade");
    m.back("return");
  });
  items.submenu("universal", [](app::MenuBuilder& m) {
    add_item(m, "bombs", "bombs");
    add_item(m, "bombchus", "bombchus");
    add_item(m, "deku nuts", "deku nuts");
    add_item(m, "din's fire", "din's fire");
    add_item(m, "farore's wind", "farore's wind");
    add_item(m, "nayru's love", "nayru's love");
    add_item(m, "ocarina", "ocarina");
    static constexpr std::array<std::string_view, 5> kBottleLabels = {
        "bottle a", "bottle b", "bottle c", "bottle d", "bottle e"};
    const std::span<const std::string_view> choices(g_bottle_choices.data(),
                                                    bottle_choice_count());
    for (usize b = 0; b < kBottleLabels.size(); ++b) {
      add_choice(m, kBottleLabels[b], [b]() noexcept { return get_bottle(b); },
                 [b](i32 c) noexcept { set_bottle(b, c); }, choices)
          .choice_icons(std::span<const GamePic>(g_bottle_pictures.data(), choices.size()));
      picture(m, kBottleLabels[b]);
    }
    m.check("business scrub seed",
            []() noexcept { return int_or_unknown(stock_hash(kScrubSeed)) > 0; },
            [](bool on) noexcept {
              set_int(stock_hash(kScrubSeed), on ? 1 : 0);
              set_bool(is_get_hash(kScrubSeed), on);
            })
        .log_label("business scrub seed:");
    picture(m, "business scrub seed");
    m.back("return");
  });
  items.back("return");
}

// inventory > ammo.
void build_ammo(app::MenuBuilder& m) noexcept {
  for (const ammo_t& ammo : game::data::ammo()) {
    const std::string_view label(ammo.label);
    add_number(m, label,
               {.get = get_ammo, .set = set_ammo, .max = max_ammo, .fill = fill_ammo,
                .data = &ammo});
    picture(m, label);
  }
  m.back("return");
}

// inventory > equipment items.
void build_equipment(app::MenuBuilder& m) noexcept {
  m.heading("swords");
  add_item(m, "kokiri sword", "kokiri sword");
  add_item(m, "master sword", "master sword");
  g_big_swords.items = {find_item("giant's knife"), find_item("broken giant's knife"),
                        find_item("biggoron's sword")};
  g_big_swords.n = 3;
  if (g_big_swords.items[0] && g_big_swords.items[1] && g_big_swords.items[2]) {
    add_choice(m, "big sword", []() noexcept { return get_owned_group(&g_big_swords); },
               [](i32 c) noexcept { set_owned_group(&g_big_swords, c); }, kBigSwordNames)
        .choice_icons(kBigSwordPictures);
    picture(m, "big sword");
  }
  m.heading("shields");
  add_item(m, "deku shield", "deku shield");
  add_item(m, "hylian shield", "hylian shield");
  add_item(m, "mirror shield", "mirror shield");
  m.heading("tunics");
  add_item(m, "goron tunic", "goron tunic");
  add_item(m, "zora tunic", "zora tunic");
  m.heading("boots");
  add_item(m, "iron boots", "iron boots");
  add_item(m, "hover boots", "hover boots");
  m.heading("other");
  add_item(m, "lenses of truth", "lens of truth");
  const inv_item_t* agony = agony_stone();
  m.check("echo gem", [agony]() noexcept { return get_owned(agony); },
          [agony](bool on) noexcept { set_owned(agony, on); });
  picture(m, "echo gem");
  // one mask at a time, like the trade slots; the amiibo masks have a slot of their own
  add_trade(m, "mask slot", &g_slots[kSlotMasks]);
  add_trade(m, "amiibo mask", &g_slots[kSlotAmiibo]);
  m.back("return");
}

// inventory > collection.
void build_collection(app::MenuBuilder& m) noexcept {
  using game::UpgradeKind;
  m.heading("quest rewards");
  add_item(m, "fairy ocarina", "fairy ocarina");
  add_item(m, "ocarina of time", "ocarina of time");
  add_item(m, "gerudo card", "gerudo membership card");
  m.heading("strength upgrades");
  m.check("goron's bracelet",
          []() noexcept { return upgrade_now(UpgradeKind::Bracelet) > 0; },
          [](bool on) noexcept {
            upgrade_set(UpgradeKind::Bracelet, on ? 1 : 0);
            write_strength(on ? 1 : 0, upgrade_now(UpgradeKind::Gauntlets));
          });
  picture(m, "goron's bracelet");
  add_upgrade(m, "gauntlets", UpgradeKind::Gauntlets);
  m.heading("capacity upgrades");
  add_upgrade(m, "scale", UpgradeKind::Scale);
  for (auto u = std::to_underlying(UpgradeKind::Stick); u <= std::to_underlying(UpgradeKind::Wallet);
       ++u) {
    const auto kind = static_cast<UpgradeKind>(u);
    add_upgrade(m, game::kUpgrades[u].name, kind);
  }
  m.heading("fairy upgrades");
  m.check("double defense", []() noexcept { return upgrade_now(UpgradeKind::Defense) > 0; },
          [](bool on) noexcept {
            field_set(data_double_defense.f[0], on ? 1 : 0);
            upgrade_set(UpgradeKind::Defense, on ? 1 : 0);
          });
  picture(m, "double defense");
  // The Great Fairy of Power's stronger spin attack: her event gives no item, and the only thing
  // it leaves in the save is that it was played.
  constexpr u32 kSpinAttack = 0x8FA2608Eu;  // HavePlayedEvent.Dm_FairyFountain_Power
  m.check("spin attack", []() noexcept { return get_bool(kSpinAttack).value_or(false); },
          [](bool on) noexcept { set_bool(kSpinAttack, on); })
      .hint("the great fairy of power's: a stronger spin attack");
  m.submenu("magic", [](app::MenuBuilder& mg) {
    add_number(mg, "magic",
               {.get = get_magic, .set = set_magic, .max = max_magic, .fill = fill_magic})
        .hint("d-left/right: change   L: fill (set the meter first)");
    picture(mg, "magic");
    add_upgrade(mg, game::kUpgrades[std::to_underlying(UpgradeKind::Magic)].name,
                UpgradeKind::Magic);
    mg.back("return");
  });
  picture(m, "magic");
  m.heading("collectibles");
  add_number(m, "skulltulas",
             {.get = get_number, .set = set_skulltulas, .max = max_skulltulas,
              .data = &data_skulltulas});
  picture(m, "skulltulas");
  m.end_group();
  m.back("return");
}

// inventory > quest items and songs.
void build_quest_items(app::MenuBuilder& m) noexcept {
  constexpr int kSpiritualStones = 3;  // data_quest_items: the stones, then the medallions
  for (const auto [i, item] : std::views::enumerate(game::data::quest_items())) {
    if (i == 0)
      m.heading("spiritual stones");
    else if (i == kSpiritualStones)
      m.heading("medallions");
    add_flag(m, &item);
  }
  m.back("return");
}

void build_songs(app::MenuBuilder& m) noexcept {
  m.heading("normal songs");
  for (const flag_t& song : game::data::songs()) {
    if (std::string_view(song.label) == "minuet of forest")  // the warp songs follow
      m.heading("warp songs");
    add_flag(m, &song);
  }
  m.back("return");
}

// The dungeon's small keys, if it has any. Their fields are named a little differently from the
// dungeons.
void add_small_keys(app::MenuBuilder& m, std::string_view dungeon) noexcept {
  struct KeyName {
    std::string_view keys, dungeon;
  };
  static constexpr std::array<KeyName, 8> kKeyNames = {{
      {"forest temple", "forest temple"},
      {"fire temple", "fire temple"},
      {"water temple", "water temple"},
      {"shadow temple", "shadow temple"},
      {"spirit temple", "spirit temple"},
      {"bottom of the well", "bottom of well"},
      {"gerudo training ground", "gerudo training"},
      {"inside ganon's castle", "ganon's castle"},
  }};
  for (const auto& kn : kKeyNames) {
    if (kn.dungeon != dungeon)
      continue;
    for (const number_t& keys : game::data::small_keys()) {
      if (std::string_view(keys.label) == kn.keys) {
        add_number(m, "small keys",
                   {.get = get_number, .set = set_number, .max = max_small_keys,
                    .data = &keys});
      }
    }
  }
}

// A menu for each dungeon: its map, compass and boss key, then its small keys.
void build_dungeons(app::MenuBuilder& m) noexcept {
  const auto& env = game::active_env();
  const u32 map_screen = env ? static_cast<u32>(env.build->vt_map_screen) : 0;
  for (const dungeon_t& dg : game::data::dungeons()) {
    m.submenu(dg.label, [&](app::MenuBuilder& dm) {
      for (const flag_t& f : dg.items)
        add_flag(dm, &f, map_screen);
      add_small_keys(dm, dg.label);
      dm.back("return");
    });
  }
  m.back("return");
}

// --- link -----------------------------------------------------------------------------------------

void act_reset_js_height() noexcept {
  auto p = game::link_js_height_ptr();
  const bool ok = p.valid() && p.write(std::numeric_limits<f32>::max()).has_value();
  render::post_notice(ok ? "jump height reset to maximum" : "jump height unavailable or read-only");
}

template <usize Axis>
void text_axis(StringSink& out) noexcept {
  static constexpr char kNames[] = "xyz";
  out.push_back(kNames[Axis]);
  out.cat(": ");
  if (const auto p = game::link_drawn_pos(); p.has_value())
    out.cat(Fixed{Axis == 0 ? p->x : (Axis == 1 ? p->y : p->z), 2});
  else
    out.cat("-");
}

void text_js_height(StringSink& out) noexcept {
  auto p = game::link_js_height_ptr();
  std::optional<f32> h;
  if (p.valid()) {
    if (const auto v = p.read(); v.has_value())
      h = *v;
  }
  FixedString<32> value;
  auto vs = value.sink();
  WatchesFeature::format_js_height(h, vs);
  app::trf(out, "jump height: %s", value.c_str());
}

void text_age(StringSink& out) noexcept {
  const int a = age_feature().current();
  const FixedString<16> age(app::tr(a == kAgeAdult ? "adult" : (a == kAgeChild ? "child" : "-")));
  app::trf(out, "current age: %s", age.c_str());
}

// The map as the warps menu names it, with its age.
void text_map(StringSink& out) noexcept {
  const auto map = game::current_map();
  if (map.empty()) {
    out.cat(app::tr("map: -"));
    return;
  }
  for (const warp_map_t& wm : game::data::warp_maps()) {
    if (map.view() == std::string_view(wm.name)) {
      app::trf(out, "map: %s%s", FixedString<64>(app::tr(std::string_view(wm.label))).c_str(),
               wm.category == WC_CHILD ? " (child)" : (wm.category == WC_ADULT ? " (adult)" : ""));
      return;
    }
  }
  app::trf(out, "map: %s", map.c_str());
}

void text_hs_storage(StringSink& out) noexcept {
  const auto hs = hsstore_feature().read_state();
  const FixedString<16> have(app::tr(hs.has_value() ? (hs->stored ? "yes" : "no") : "-"));
  app::trf(out, "hookshot storage: %s", have.c_str());
}

// --- link > equips: the gz equipment picker --------------------------------------------------------

// Link's gear picked over the running game, drawn as the game's item wheel: a row per kind (swords,
// shields, tunics, boots, ocarinas, masks and the lens), d-left/right along it, d-up/down the next
// kind, A puts the picked one on, B leaves, minus its options. One not owned is given and put on,
// only put on, or can't be picked, as that kind's option says (settings.ini unowned_<kind>).
enum Unowned : i32 { kUnownedGive, kUnownedWearOnly, kUnownedLocked };
constexpr std::array<std::string_view, 3> kUnownedNames = {"give and equip", "equip only", "can't pick"};

struct EquipChoice {
  std::string_view name;
  const char* actor;       // PlayerStatus.Equip* ("": nothing)
  std::string_view label;  // its inventory item (find_item), none for nothing
  GamePic pic;
};
constexpr auto kSwordChoices = std::to_array<EquipChoice>({
    {"no sword", "", {}, GamePic::None},
    {"kokiri sword", "Weapon_Sword_Kokiri", "kokiri sword", GamePic::SwordKokiri},
    {"master sword", "Weapon_Sword_Master", "master sword", GamePic::SwordMaster},
    {"giant's knife", "Weapon_Sword_Giant", "giant's knife", GamePic::SwordGiant},
    {"broken giant's knife", "Weapon_Sword_BrokenGiant", "broken giant's knife", GamePic::SwordBroken},
    {"biggoron's sword", "Weapon_Sword_Biggoron", "biggoron's sword", GamePic::SwordBiggoron},
});
constexpr auto kShieldChoices = std::to_array<EquipChoice>({
    {"no shield", "", {}, GamePic::None},
    {"deku shield", "Weapon_Shield_Deku", "deku shield", GamePic::ShieldDeku},
    {"hylian shield", "Weapon_Shield_Hylian", "hylian shield", GamePic::ShieldHylian},
    {"mirror shield", "Weapon_Shield_Mirror", "mirror shield", GamePic::ShieldMirror},
});
constexpr auto kTunicChoices = std::to_array<EquipChoice>({
    // its own name gets no icon on the wheel; the child's tunic is the same green one
    {"kokiri tunic", "Armor_Adult_Normal", {}, GamePic::TunicKokiri},
    {"goron tunic", "Armor_Adult_Goron", "goron tunic", GamePic::TunicGoron},
    {"zora tunic", "Armor_Adult_Zora", "zora tunic", GamePic::TunicZora},
});
// The Kokiri boots are no item (worn: none), so on the game's wheel they're the empty box.
constexpr auto kBootsChoices = std::to_array<EquipChoice>({
    {"kokiri boots", "", {}, GamePic::BootsKokiri},
    {"iron boots", "Armor_Adult_HeavyBoot", "iron boots", GamePic::BootsIron},
    {"hover boots", "Armor_Adult_HoverBoot", "hover boots", GamePic::BootsHover},
});
// The ocarina Link owns (as link > inventory's ocarina): no ocarina takes it away.
constexpr auto kOcarinaChoices = std::to_array<EquipChoice>({
    {"no ocarina", "", {}, GamePic::None},  // on the wheel: always last
    {"fairy ocarina", "Item_Ocarina_Fairy", "fairy ocarina", GamePic::OcarinaFairy},
    {"ocarina of time", "Item_Ocarina_Time", "ocarina of time", GamePic::OcarinaTime},
});
// The head slot (PlayerStatus.EquipHeadArmor, murmur3): a mask or the lens of truth.
constexpr u32 kGdStrHeadArmor = 0x59D9C7B3u;
constexpr auto kHeadChoices = std::to_array<EquipChoice>({
    {"no mask or lens", "", {}, GamePic::None},
    {"keaton mask", "Armor_Child_Mask_Keaton", "keaton mask", GamePic::MaskKeaton},
    {"skull mask", "Armor_Child_Mask_Skull", "skull mask", GamePic::MaskSkull},
    {"spooky mask", "Armor_Child_Mask_Spooky", "spooky mask", GamePic::MaskSpooky},
    {"bunny hood", "Armor_Child_Mask_Bunny", "bunny hood", GamePic::MaskBunny},
    {"goron mask", "Armor_Child_Mask_Goron", "goron mask", GamePic::MaskGoron},
    {"zora mask", "Armor_Child_Mask_Zora", "zora mask", GamePic::MaskZora},
    {"gerudo mask", "Armor_Child_Mask_Gerudo", "gerudo mask", GamePic::MaskGerudo},
    {"mask of truth", "Armor_Child_Mask_Truth", "truth mask", GamePic::MaskTruth},
    {"fairy-kid mask", "Armor_Child_Mask_Amiibo0", "fairy-kid mask", GamePic::MaskFairyKid},
    {"princess mask", "Armor_Child_Mask_Amiibo1", "princess mask", GamePic::MaskPrincess},
    {"lenses of truth", "Armor_GlassTruth", "lens of truth", GamePic::Lens},
});
static_assert(kSwordChoices.size() <= render::kQuickPickMax && kShieldChoices.size() <= render::kQuickPickMax &&
              kHeadChoices.size() <= render::kQuickPickMax);

struct EquipKind {
  std::string_view name;  // for the log and the notice
  u32 field;              // PlayerStatus.Equip*
  std::span<const EquipChoice> choices;
  std::string_view plural;  // the picker's title, and its d-up/down prompts
  bool box_last;            // by type, the empty one after the rest (else first)
};
enum : i32 { kKindSword, kKindShield, kKindTunic, kKindBoots, kKindOcarina, kKindHead, kKindCount };
constexpr std::array<EquipKind, kKindCount> kEquipKinds = {{
    {"sword", GD_STR_SWORD, kSwordChoices, "Swords", true},
    {"shield", GD_STR_SHIELD, kShieldChoices, "Shields", true},
    {"tunic", GD_STR_TUNIC, kTunicChoices, "Tunics", true},
    {"boots", GD_STR_BOOTS, kBootsChoices, "Boots", false},
    {"ocarina", GD_STR_OCARINA, kOcarinaChoices, "Ocarinas", true},
    {"masks and lens", kGdStrHeadArmor, kHeadChoices, "Masks and Lens", true},
}};
constexpr std::array<i32, kKindCount> kNoneWanted = [] {
  std::array<i32, kKindCount> a{};
  a.fill(-1);
  return a;
}();
constinit std::array<i32, kKindCount> g_unowned{};  // Unowned, per kind (default: give)

struct EquipPicker {
  bool open = false;
  i32 kind = 0;
  i32 picked = 0;
  std::array<i32, kKindCount> wanted = kNoneWanted;  // a choice queued to be put on (its row shows it until it is)
};
constinit EquipPicker g_pick{};
constinit i32 g_last_kind = 0;  // the kind link > equips opens the picker on: the last one shown (kept)
constinit u16 g_equip_options_page = app::MenuBuilder::kNoPage;  // minus in the picker: the unowned settings
constinit bool g_pick_in_options = false;  // the picker waits while its options page is open

i32 choice_count(i32 kind) noexcept { return static_cast<i32>(kEquipKinds[static_cast<usize>(kind)].choices.size()); }
const EquipChoice& choice_at(i32 kind, i32 i) noexcept {
  return kEquipKinds[static_cast<usize>(kind)].choices[static_cast<usize>(i)];
}

bool equip_owned(i32 kind, i32 i) noexcept {
  const EquipChoice& c = choice_at(kind, i);
  if (c.label.empty())
    return true;
  const inv_item_t* item = find_item(c.label);
  return item && get_owned(item);
}

bool equip_pickable(i32 kind, i32 i) noexcept {
  return kind == kKindOcarina || g_unowned[static_cast<usize>(kind)] != kUnownedLocked || equip_owned(kind, i);
}

// The choice Link wears now, or -1.
i32 worn_choice(i32 kind) noexcept {
  if (kind == kKindOcarina)
    return pouch_ocarina();
  const auto gd = game::active_gamedata();
  const auto worn = gd.has_value() ? gd->get_str(kEquipKinds[static_cast<usize>(kind)].field) : std::nullopt;
  if (!worn.has_value())
    return -1;
  const std::string_view w = worn->view();
  for (i32 i = 0; i < choice_count(kind); ++i) {
    if (w == choice_at(kind, i).actor)
      return i;
  }
  return -1;
}

// Steps: 0 write PlayerStatus.Equip* and re-apply Link's gear (as taking gear off does), 1 redraw
// the HUD. Queued after the give's own jobs (a big sword taken off), so it runs last.
// args: kind, choice.
app::JobStatus job_equip(app::JobState& st) noexcept {
  const i32 kind = static_cast<i32>(st.args[0]);
  const EquipKind& k = kEquipKinds[static_cast<usize>(kind)];
  const EquipChoice& c = choice_at(kind, static_cast<i32>(st.args[1]));
  i32& wanted = g_pick.wanted[static_cast<usize>(kind)];
  if (st.step == 0) {
    const auto gd = game::active_gamedata();
    if (!gd.has_value() || !gd->set_str(k.field, c.actor)) {
      wanted = -1;
      return app::JobStatus::Done;
    }
    const uptr owner = game::link_equip_owner();
    if (!owner) {
      platform::log_printf("%.*s: owner of Link's equipment not found", app::pf_len(c.name), c.name.data());
      wanted = -1;
      return app::JobStatus::Done;
    }
    game::equip_all_now(owner);
    return app::JobStatus::Continue;
  }
  (void)game::hud_refresh_now();
  wanted = -1;
  platform::log_printf("%.*s = %.*s", app::pf_len(k.name), k.name.data(), app::pf_len(c.name), c.name.data());
  return app::JobStatus::Done;
}

void equip_choice(i32 kind, i32 i) noexcept {
  if (kind < 0 || kind >= kKindCount || i < 0 || i >= choice_count(kind))
    return;
  const EquipChoice& c = choice_at(kind, i);
  if (kind == kKindOcarina) {  // owning it is having it
    set_ocarina(i);
    render::post_noticef("ocarina: %.*s", app::pf_len(c.name), c.name.data());
    return;
  }
  if (!equip_owned(kind, i) && g_unowned[static_cast<usize>(kind)] == kUnownedGive) {
    if (const inv_item_t* item = find_item(c.label)) {
      const auto at = std::ranges::find(g_big_swords.items, item);
      const bool group_ok = g_big_swords.n == 3 && g_big_swords.items[0] && g_big_swords.items[1] &&
                            g_big_swords.items[2];
      if (at != g_big_swords.items.end() && group_ok)  // one big sword at a time, as inventory > big sword
        set_owned_group(&g_big_swords, static_cast<i32>(at - g_big_swords.items.begin()) + 1);
      else
        set_owned(item, true);
    }
  }
  g_pick.wanted[static_cast<usize>(kind)] = i;
  (void)app::job_queue().submit(job_key(JobKind::Equip, static_cast<u32>(kind)), job_equip,
                                {static_cast<u64>(kind), static_cast<u64>(i), 0, 0});
  render::post_noticef("equipped: %.*s", app::pf_len(c.name), c.name.data());
}

// A choice's name as the game's menus write it: each word capitalised but "of", "or" and "and"
// (after a hyphen too: "Fairy-Kid Mask"), and the game's own spellings where they differ.
FixedString<32> game_title(std::string_view name) noexcept {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 1> kOwn = {{
      {"biggoron's sword", "Biggoron Sword"},
  }};
  for (const auto& [from, to] : kOwn)
    if (name == from)
      return FixedString<32>(to);
  FixedString<32> out;
  usize i = 0;
  while (i < name.size()) {
    usize j = i;
    while (j < name.size() && name[j] != ' ' && name[j] != '-')
      ++j;
    const std::string_view word = name.substr(i, j - i);
    const bool small = i > 0 && (word == "of" || word == "or" || word == "and");
    for (usize k = 0; k < word.size(); ++k) {
      const char ch = word[k];
      out.push_back(k == 0 && !small && ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch);
    }
    if (j < name.size())
      out.push_back(name[j]);
    i = j + 1;
  }
  return out;
}

// The gz picker's order, as the game's wheel: by type, the empty box last where the kind has it so,
// the one worn first, the empty box too when nothing is worn (but no ocarina: always last). Returns the count.
i32 box_choice(i32 kind) noexcept;
constexpr usize kPickMax = render::kQuickPickMax;
i32 pick_order(i32 kind, std::array<i32, kPickMax>& order) noexcept {
  const EquipKind& kd = kEquipKinds[static_cast<usize>(kind)];
  const i32 n = std::min<i32>(choice_count(kind), static_cast<i32>(kPickMax));
  const i32 box = box_choice(kind);
  i32 k = 0;
  for (i32 c = 0; c < n; ++c)
    if (c != box || !kd.box_last)
      order[static_cast<usize>(k++)] = c;
  if (box >= 0 && kd.box_last)
    order[static_cast<usize>(k++)] = box;
  const i32 wanted = g_pick.wanted[static_cast<usize>(kind)];
  const i32 worn = wanted >= 0 ? wanted : worn_choice(kind);
  for (i32 i = 1; i < k; ++i)
    if (order[static_cast<usize>(i)] == worn && !(worn == box && kind == kKindOcarina)) {
      std::rotate(order.begin(), order.begin() + i, order.begin() + i + 1);
      break;
    }
  return k;
}

// The gz picker: over the game, as the actor browser (the menu closes and the game runs on), centred
// on a black panel; its buttons are its own till it ends (equip_pick_frame). Starts on the one worn.
void open_equip_pick(i32 kind) noexcept {
  g_pick.kind = kind;
  g_last_kind = kind;
  g_pick.picked = 0;  // a place in pick_order: the one worn is first
  g_pick.open = true;
  app::menu_system().set_open(false);
}

void equip_pick_ui_frame(render::UiFrame& ui) noexcept {
  if (!g_pick.open || app::menu_system().is_open())
    return;
  const i32 kind = g_pick.kind;
  std::array<i32, kPickMax> order{};
  const i32 n = pick_order(kind, order);
  render::QuickPickFrame& qp = ui.quick_pick;
  qp = {};
  qp.visible = true;
  qp.count = static_cast<u8>(n);
  qp.selected = static_cast<u8>(std::clamp(g_pick.picked, 0, n - 1));
  copy_to_array(qp.title, app::tr(kEquipKinds[static_cast<usize>(kind)].plural));
  const i32 worn = worn_choice(kind);
  for (i32 i = 0; i < n; ++i) {
    const i32 c = order[static_cast<usize>(i)];
    const EquipChoice& ch = choice_at(kind, c);
    qp.pics[static_cast<usize>(i)] = ch.pic;
    copy_to_array(qp.names[static_cast<usize>(i)], game_title(ch.name).view());
    if (c == worn)
      qp.worn_plus1 = static_cast<u8>(i + 1);
    if (!equip_pickable(kind, c))
      qp.dim = static_cast<u16>(qp.dim | (1u << i));
  }
  qp.page = static_cast<u8>(kind);
  qp.pages = static_cast<u8>(kKindCount);
  // the controls, in the band at the top
  copy_to_array(qp.hint_pick, app::tr("to equip"));
  copy_to_array(qp.hint_move, app::tr("to choose"));
  copy_to_array(qp.hint_leave, app::tr("to leave"));
  copy_to_array(qp.hint_options, app::tr("options"));
  const auto plural = [](i32 kd) noexcept { return app::tr(kEquipKinds[static_cast<usize>(kd)].plural); };
  copy_to_array(qp.hint_up, plural((kind + kKindCount - 1) % kKindCount));
  copy_to_array(qp.hint_down, plural((kind + 1) % kKindCount));
}

// The choice with no actor (nothing, or the Kokiri boots): the empty one, or -1.
i32 box_choice(i32 kind) noexcept {
  for (i32 c = 0; c < choice_count(kind); ++c)
    if (*choice_at(kind, c).actor == '\0')
      return c;
  return -1;
}

// The picker's buttons still held when it ends stay hidden from the game till let go: A would make
// Link act, B would draw his sword away.
constinit u32 g_hidden_till_up = 0;

// The gz picker's frame, while it shows (the menu closed): d-left/right pick, d-up/down the next
// gear's row, A equips (the picker stays), B ends it, minus opens its options (the picker back after). The game doesn't see those buttons, nor, once it
// ends, those still held till let go. The menu opened ends it.
constexpr u32 kPickOurs = app::btn::DLeft | app::btn::DRight | app::btn::DUp | app::btn::DDown | app::btn::A |
                          app::btn::B | app::btn::Minus;
void equip_pick_frame() noexcept {
  static constinit u32 was = 0;
  static constinit bool was_open = false;
  const u32 now = platform::held_with_remote(platform::npad_input());
  u32 pressed = g_pick.open && was_open ? now & ~was : 0u;  // not the press that opened it
  // a d-pad direction held: again after 12 frames, then every 3 (as the menu's)
  constexpr u32 kDirs = app::btn::DLeft | app::btn::DRight | app::btn::DUp | app::btn::DDown;
  constexpr i32 kRepeatFirst = 12, kRepeatEvery = 3;
  static constinit i32 held_frames = 0;
  const u32 dir = now & kDirs;
  held_frames = dir && (dir == (was & kDirs)) ? held_frames + 1 : 0;
  if (g_pick.open && was_open && held_frames > kRepeatFirst && (held_frames - kRepeatFirst) % kRepeatEvery == 1)
    pressed |= dir;
  was = now;
  g_hidden_till_up &= now;
  platform::npad_input().arbitrator().hide_from_all |= g_hidden_till_up;
  if (g_pick.open && app::menu_system().is_open()) {
    if (!g_pick_in_options)
      g_pick.open = false;  // the menu opened over it: it ends
    was_open = false;        // (back from its options: not the press that closed them)
    return;
  }
  if (g_pick_in_options) {  // back from the options: the button that closed them stays the menu's
    g_pick_in_options = false;
    g_hidden_till_up |= kPickOurs & now;
    platform::npad_input().arbitrator().hide_from_all |= g_hidden_till_up;
  }
  was_open = g_pick.open;
  if (!g_pick.open)
    return;
  platform::npad_input().arbitrator().hide_from_all |= kPickOurs;
  std::array<i32, kPickMax> order{};
  const i32 n = pick_order(g_pick.kind, order);
  const i32 choice = order[static_cast<usize>(std::clamp(g_pick.picked, 0, n - 1))];
  auto end = [&]() noexcept {
    g_pick.open = was_open = false;
    g_hidden_till_up |= kPickOurs & now;
  };
  if (pressed & app::btn::B) {
    end();
  } else if ((pressed & app::btn::Minus) && g_equip_options_page != app::MenuBuilder::kNoPage) {
    g_pick_in_options = true;  // the menu on the options alone: B or return closes it, back here
    app::menu_system().open_alone(g_equip_options_page);
  } else if (pressed & app::btn::A) {
    if (!equip_pickable(g_pick.kind, choice)) {
      render::post_notice("not owned (see link > equips: unowned)");
      return;
    }
    equip_choice(g_pick.kind, choice);
    g_pick.picked = 0;  // it's worn now: first, the picker staying open (B leaves)
  } else if (pressed & app::btn::DLeft) {
    g_pick.picked = (g_pick.picked + n - 1) % n;
  } else if (pressed & app::btn::DRight) {
    g_pick.picked = (g_pick.picked + 1) % n;
  } else if (pressed & (app::btn::DUp | app::btn::DDown)) {
    const i32 kind = (g_pick.kind + ((pressed & app::btn::DDown) ? 1 : kKindCount - 1)) % kKindCount;
    g_pick.open = false;
    open_equip_pick(kind);
  }
}

// The picker's options (minus): what a pick that isn't owned does, per kind.
void build_equip_options(app::MenuBuilder& eq) noexcept {
  eq.setting_choice("swords", g_unowned[kKindSword], kUnownedNames)
      .hint("a sword picked that isn't owned: given and equipped, equipped only, or can't be picked")
      .setting_choice("shields", g_unowned[kKindShield], kUnownedNames)
      .hint("a shield picked that isn't owned: given and equipped, equipped only, or can't be picked")
      .setting_choice("tunics", g_unowned[kKindTunic], kUnownedNames)
      .hint("a tunic picked that isn't owned: given and equipped, equipped only, or can't be picked")
      .setting_choice("boots", g_unowned[kKindBoots], kUnownedNames)
      .hint("boots picked that aren't owned: given and equipped, equipped only, or can't be picked")
      .setting_choice("masks and lens", g_unowned[kKindHead], kUnownedNames)
      .hint("a mask or the lens picked that isn't owned: given and equipped, equipped only, or can't be picked")
      .back("return");
}

// link > status: health, heart containers and rupees (the age row is the age feature's).
void build_status(app::MenuBuilder& m) noexcept {
  add_number(m, "current health",
             {.get = get_health, .set = set_health, .max = max_health, .fill = fill_health,
              .text = hearts_text})
      .hint("d-left/right: change by a quarter heart   L: fill");
  add_number(m, "heart containers",
             {.get = get_containers, .set = set_containers, .max = max_containers, .min = 1});
  add_number(m, "rupees",
             {.get = get_rupees, .set = set_rupees, .max = max_rupees, .fill = fill_rupees});
}

// link: its pages, then what can only be read, under return after a blank line.
void build_link(app::MenuBuilder& link) noexcept {
  link.submenu("status", build_status);
  link.action("equips", []() noexcept { open_equip_pick(g_last_kind); })
      .hint("L: Link's gear, picked over the game (minus there: what a pick not owned does; also {equips})");
  g_equip_options_page = app::menu_system().create_page("equips: not owned").value_or(app::MenuBuilder::kNoPage);
  if (g_equip_options_page != app::MenuBuilder::kNoPage)
    app::menu_system().rebuild_page(g_equip_options_page, build_equip_options);
  link.action("reset jump height", act_reset_js_height)
      .hint("L: set the threshold to maximum once (also {reset_jump})")
      .back("return")
      .dynamic_value("", [](StringSink&) noexcept {})
      .heading("position")
      .dynamic_value("", text_axis<0>)
      .dynamic_value("", text_axis<1>)
      .dynamic_value("", text_axis<2>)
      .dynamic_value("", text_js_height)
      .end_group()
      .dynamic_value("", text_age)
      .dynamic_value("", text_map)
      .dynamic_value("", text_hs_storage);
}

}  // namespace

constinit InventoryFeature g_inventory{};

void InventoryFeature::on_frame(bool /*menu_open*/) noexcept {
  pouch_frame();
  // its bind (settings > rebind commands): the picker over the game, as link > equips; again closes it
  if (app::binds().triggered(app::Command::Equips)) {
    if (g_pick.open)
      g_pick.open = false;
    else
      open_equip_pick(g_last_kind);
  }
  equip_pick_frame();
}

void InventoryFeature::on_ui_frame(render::UiFrame& ui) noexcept { equip_pick_ui_frame(ui); }

void InventoryFeature::on_settings(app::SettingsVisitor& v) noexcept {
  v.visit("unowned_swords", g_unowned[kKindSword], kUnownedGive, kUnownedLocked);
  v.visit("unowned_shields", g_unowned[kKindShield], kUnownedGive, kUnownedLocked);
  v.visit("unowned_tunics", g_unowned[kKindTunic], kUnownedGive, kUnownedLocked);
  v.visit("unowned_boots", g_unowned[kKindBoots], kUnownedGive, kUnownedLocked);
  v.visit("unowned_masks", g_unowned[kKindHead], kUnownedGive, kUnownedLocked);
  v.visit("equips_last", g_last_kind, 0, kKindCount - 1);
}

void InventoryFeature::on_menu(app::MenuBuilder& root) noexcept {
  g_numbers.clear();
  fill_choice_tables();
  root.submenu("link", build_link);
  root.submenu("inventory", [](app::MenuBuilder& inv) {
    inv.submenu("items", build_items).hint("the game's L/R quick menus need 2+ items");
    inv.submenu("ammo", build_ammo)
        .submenu("equipment items", build_equipment)
        .submenu("collection", build_collection)
        .submenu("quest items", build_quest_items)
        .submenu("songs", build_songs)
        .submenu("dungeon items", build_dungeons)
        .back("return");
  });
}

bool InventoryFeature::remote_give(std::string_view args, StringSink& out) noexcept {
  if (args.empty()) {
    out.cat("err: give <item_name>\n");
    return false;
  }
  const bool ok = game::pouch_add_now(args, false);
  game::pouch_refresh_ui();
  out.cat(ok ? "give ok\n" : "err: give refused\n");
  return ok;
}

bool InventoryFeature::remote_remove(std::string_view args, StringSink& out) noexcept {
  if (args.empty()) {
    out.cat("err: remove <item_name>\n");
    return false;
  }
  // the game's remove says nothing back: refused only with no pouch to remove from
  const bool ok = game::pouch_remove_now(args);
  game::pouch_refresh_ui();
  out.cat(ok ? "remove ok\n" : "err: remove refused\n");
  return ok;
}

// "equip shield <actor>": the shield Link wears, at once (debugging).
bool InventoryFeature::remote_equip(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const std::string_view slot = next_token(rest);
  const std::string_view item = sv_slice(next_token(rest), 0, 63);
  if (!iequals(slot, "shield") || item.empty() || !game::pouch_equip_shield_now(item))
    return app::reply_err(out, "equip: shield <actor name> (Weapon_Shield_Deku, _Hylian, _Mirror), "
                               "Link's gear found");
  return app::reply_printf(out, true, "equip shield %.*s", app::pf_len(item), item.data());
}

// "button <0..3> [<item>]": an item button's choice, or put an item on it.
bool InventoryFeature::remote_button(std::string_view args, StringSink& out) noexcept {
  std::string_view rest = args;
  const i32 slot = app::parse_int(next_token(rest)).value_or(-1);
  const std::string_view item = next_token(rest);
  u32 was = 0;
  const bool ok = slot >= 0 && game::pouch_button(static_cast<usize>(slot), item, &was);
  if (ok && !item.empty())
    refresh_hud_screen();
  return app::reply_printf(out, ok, "button %d: was %#x%s%.*s", slot, was,
                           item.empty() ? "" : ", now ", app::pf_len(item), item.data());
}

std::span<const app::FeatureVerb> InventoryFeature::remote_verbs() const noexcept {
  static constexpr std::array kVerbs{
      app::feature_verb("give", &InventoryFeature::remote_give),
      app::feature_verb("remove", &InventoryFeature::remote_remove),
      app::feature_verb("equip", &InventoryFeature::remote_equip),
      app::feature_verb("button", &InventoryFeature::remote_button)};
  return kVerbs;
}

}  // namespace gz::features
