#include <array>
#include <string_view>

#include "core/string.hpp"
#include "features/link/hsstore.hpp"
#include "features/saves/memfile.hpp"
#include "game/env.hpp"
#include "game/hookshot.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

namespace {

using game::HookshotError;
using game::HookshotRecordSnapshot;
using game::HookshotRefKind;
using game::kHookshotWeapons;

constexpr i32 kHookWaitFrames = 30;

constinit u8 g_pending = 0;  // bit i: kHookshotWeapons[i] still to put back
constinit HookshotRecordSnapshot g_unlinked{};

bool references_actor(const game::HookshotActorRef& r) noexcept {
  return r.kind == HookshotRefKind::Banc || r.kind == HookshotRefKind::Session;
}

// `snap` with its links to actors other than Link and the hook emptied; nullptr if it has none.
const HookshotRecordSnapshot* without_actor_refs(const HookshotRecordSnapshot& snap) noexcept {
  g_unlinked = snap;
  bool any = false;
  for (auto* r : {&g_unlinked.attachment, &g_unlinked.hit, &g_unlinked.component.cached_hook,
                  &g_unlinked.component.cached_attachment}) {
    if (references_actor(*r)) {
      *r = {};
      any = true;
    }
  }
  return any ? &g_unlinked : nullptr;
}

std::string_view attachment_name(const HookshotRecordSnapshot& snap) noexcept {
  return references_actor(snap.attachment) ? cstr_view(snap.attachment.name.data(), snap.attachment.name.size())
                                           : std::string_view("none");
}

}  // namespace

void capture_hookshots(MemfileSlot& slot) noexcept {
  const auto& env = game::active_env();
  if (!game::hookshot_apply_supported(env))
    return;
  for (usize i = 0; i < kHookshotWeapons.size(); ++i) {
    const auto& w = kHookshotWeapons[i];
    const auto h = game::resolve_hookshot(env, w.key);
    if (!h)
      continue;
    if (h->shot_active) {
      platform::log_printf("memfile save: %s not saved (a shot is out)", w.name);
      continue;
    }
    auto snap = game::capture_hookshot(env, *h);
    if (!snap) {
      platform::log_printf("memfile save: %s not saved (its state wasn't readable)", w.name);
      continue;
    }
    snap->tracked_storage = g_hsstore.storage_held(w.key);
    slot.hookshot[i] = *snap;
    if (snap->tracked_storage) {
      const Vec3 p = snap->bullet.motion.curr.pos;
      const auto att = attachment_name(*snap);
      platform::log_printf("memfile save: %s storage at %.2f, %.2f, %.2f (attached to %.*s)", w.name, p.x, p.y, p.z,
                           static_cast<int>(att.size()), att.data());
    }
  }
}

bool begin_hookshot_restore(const MemfileSlot& slot) noexcept {
  g_pending = 0;
  if (!game::hookshot_apply_supported(game::active_env()))
    return false;
  for (usize i = 0; i < kHookshotWeapons.size(); ++i) {
    const auto& snap = slot.hookshot[i];
    if (snap.version != 0 && (snap.tracked_storage || g_hsstore.storage_held(snap.key)))
      g_pending = static_cast<u8>(g_pending | (1u << i));
  }
  return g_pending != 0;
}

bool step_hookshot_restore(const MemfileSlot& slot, usize slot_idx, i32 phase_frames, bool in_place) noexcept {
  const auto& env = game::active_env();
  const int n = static_cast<int>(slot_idx + 1);
  for (usize i = 0; i < kHookshotWeapons.size(); ++i) {
    const u8 bit = static_cast<u8>(1u << i);
    if (!(g_pending & bit))
      continue;
    const auto& snap = slot.hookshot[i];
    const char* name = kHookshotWeapons[i].name;
    const auto not_restored = [&](std::string_view why) noexcept {
      platform::log_printf("memfile %d load: %s storage not restored (%.*s)", n, name, static_cast<int>(why.size()),
                           why.data());
      render::post_notice("memfile loaded, but hookshot storage couldn't be restored");
    };
    const auto h = game::resolve_hookshot(env, snap.key);
    const bool hook_ok = h && (!snap.have_hook || h->hook);
    if (!hook_ok || h->shot_active) {
      if (phase_frames >= kHookWaitFrames) {
        g_pending = static_cast<u8>(g_pending & ~bit);
        not_restored(!h ? "no weapon record" : !hook_ok ? "no Shootable_Hook" : "a shot is out");
      }
      continue;
    }
    g_pending = static_cast<u8>(g_pending & ~bit);

    auto res = game::apply_hookshot(env, *h, snap, in_place);
    const HookshotRecordSnapshot* unlinked = nullptr;
    if (!res && res.error() == HookshotError::UnresolvedRef && (unlinked = without_actor_refs(snap)))
      res = game::apply_hookshot(env, *h, *unlinked, false);
    if (!res) {
      not_restored(game::hookshot_error_str(res.error()));
      continue;
    }
    g_hsstore.sync_storage_state(snap.key, snap.tracked_storage);
    if (snap.tracked_storage) {
      const Vec3 p = snap.bullet.motion.curr.pos;
      const auto att = attachment_name(snap);
      platform::log_printf("memfile %d load: %s storage restored at %.2f, %.2f, %.2f (attached to %.*s%s)", n, name,
                           p.x, p.y, p.z, static_cast<int>(att.size()), att.data(),
                           unlinked ? ", not found: unlinked" : "");
    } else {
      platform::log_printf("memfile %d load: %s storage cleared", n, name);
    }
  }
  return g_pending == 0;
}

}  // namespace gz::features
