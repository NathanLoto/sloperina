#pragma once
#include "core/types.hpp"
#include "game/hss_aim_stability.hpp"

namespace gz::game {

struct GameEnv;

// 1.0.0 only. Call on the main/frame thread. Observers are dormant until
// a validated Hookshot or Longshot contact set is watched.
void init_hss_predictor(const GameEnv& env) noexcept;
// Main-thread logging preference only; does not enable/disable native queries.
void hss_predictor_set_diagnostic_logging(bool enabled) noexcept;
void hss_predictor_set_rejected_body_logging(bool enabled) noexcept;
void hss_predictor_watch(const GameEnv& env, uptr longshot_set, uptr hookshot_set, u32 frame, uptr hookshot_bullet = 0, uptr hookshot_body = 0, uptr hookshot_actor = 0, uptr link = 0) noexcept;

// Main thread: copy only the proposed center and dimensions, never a live shape pointer.
void hss_predictor_request(std::optional<HssOverlapRequest> request) noexcept;
// True only after a genuine filter binding for the current watched identity.
// Does not mean a result for the current aim exists or is fresh.
bool hss_predictor_bound() noexcept;
// False when the verified ordered ABI is unavailable or faulted.
bool hss_predictor_available() noexcept;
// Only a recent AIM result for the same live bullet, world and proposed
// center can drive the predictor HUD.
// Optional, read-only snapshot of the exact cached result and its acceptance.
struct HssAimQueryTrace {
  const char* reason="not_requested";
  const char* batch="none";
  bool has_result=false;
  u32 request_frame=0, native_frame=0, dropped_events=0;
  Vec3 center{};
  f32 drift=0,lead=0;
  HssAimCadence motion=HssAimCadence::Moving;
  HssAimContact guarded=HssAimContact::Unknown;
  HssAimStabilityResult samples{};
};
std::optional<HssAimContact> hss_predictor_result(u32 frame, Vec3 center,
    u8* boundary_mask=nullptr,HssAimQueryTrace* trace=nullptr) noexcept;

}  // namespace gz::game
