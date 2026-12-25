#pragma once
#include "core/types.hpp"
#include "game/hss_native_overlap.hpp"

namespace gz::game {

struct GameEnv;

// 1.0.0 only. Call on the main/frame thread. Observers are dormant until
// a validated Hookshot or Longshot contact set is watched.
void init_hss_native_diag(const GameEnv& env) noexcept;
// Main-thread logging preference only; does not enable/disable native queries.
void hss_native_set_diagnostic_logging(bool enabled) noexcept;
void hss_native_watch(const GameEnv& env, uptr longshot_set, uptr hookshot_set, u32 frame, uptr hookshot_bullet = 0, uptr hookshot_body = 0, uptr hookshot_actor = 0, uptr link = 0) noexcept;

// Main thread: copy only the proposed center and dimensions, never a live shape pointer.
void hss_native_aim_request(std::optional<HssOverlapRequest> request) noexcept;
// True only after a genuine filter binding for the current watched identity.
// Does not mean a result for the current aim exists or is fresh.
bool hss_native_aim_bound() noexcept;
// False when the verified ordered ABI is unavailable or faulted.
bool hss_native_aim_available() noexcept;
// Only a recent AIM result for the same live bullet, world and proposed
// center can drive the opt-in experimental HUD.
std::optional<HssAimContact> hss_native_aim_prediction(u32 frame, Vec3 center, u8* boundary_mask=nullptr) noexcept;

}  // namespace gz::game
