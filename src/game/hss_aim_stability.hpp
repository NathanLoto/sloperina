#pragma once
#include <string_view>
#include "game/hss_native_overlap.hpp"

namespace gz::game {

// Six axial perturbations of one estimated release point. These
// are deterministic checks, not independent draws or a probability.
constexpr HssAimContact hss_uncertain_nominal(HssAimContact c) noexcept {
  switch(c) {
    case HssAimContact::Near: return HssAimContact::Miss;
    case HssAimContact::NearClank: return HssAimContact::Clank;
    case HssAimContact::NearHookable: return HssAimContact::Hookable;
    default: return HssAimContact::Unknown;
  }
}
constexpr bool hss_sampled_aim(HssAimContact c) noexcept {
  return c==HssAimContact::SampledMiss || c==HssAimContact::SampledClank ||
      c==HssAimContact::SampledHookable;
}
// The main HUD reports the central outcome, independent of confidence.
// Near results retain the nominal contact, but have lower confidence.
constexpr HssAimContact hss_ordered_aim_nominal(HssAimContact c) noexcept {
  switch(c) {
    case HssAimContact::Hookable:
    case HssAimContact::NearHookable:
    case HssAimContact::SampledHookable: return HssAimContact::Hookable;
    case HssAimContact::Clank:
    case HssAimContact::NearClank:
    case HssAimContact::SampledClank: return HssAimContact::Clank;
    case HssAimContact::Miss:
    case HssAimContact::Near:
    case HssAimContact::SampledMiss: return HssAimContact::Miss;
    default: return HssAimContact::Unknown;
  }
}
constexpr std::string_view hss_ordered_aim_label(HssAimContact c) noexcept {
  switch(hss_ordered_aim_nominal(c)) {
    case HssAimContact::Hookable: return "Contact: hookable";
    case HssAimContact::Clank: return "Contact: clank";
    case HssAimContact::Miss: return "Contact: no";
    default: return "Contact: unknown";
  }
}
// Optional diagnostic text is independent of the central label and color.
// Do not present axial checks as a statistical probability.
constexpr std::string_view hss_ordered_aim_confidence_label(HssAimContact c,u8 boundary) noexcept {
  if (hss_ordered_aim_nominal(c)==HssAimContact::Unknown)
    return "Confidence: unavailable";
  if (boundary) return "Confidence: mixed nearby checks";
  switch(c) {
    case HssAimContact::SampledMiss:
    case HssAimContact::SampledClank:
    case HssAimContact::SampledHookable: return "Confidence: 7/7 checks";
    case HssAimContact::Near:
    case HssAimContact::NearClank:
    case HssAimContact::NearHookable: return "Confidence: uncertain";
    default: return "Confidence: strong estimate";
  }
}
// Main-thread motion estimator for the smooth-aim one-frame lead.
// Retain the existing thresholds and hysteresis; all modes now query
// once per frame and may run a complete six-point batch.
struct HssAimMotionTracker {
  Vec3 previous{};
  u32 previous_frame=0;
  u8 calmer=0;
  bool valid=false;
  bool velocity_valid=false;
  Vec3 velocity{}, lead{};
  HssAimCadence mode=HssAimCadence::Moving;

  void reset() noexcept { *this={}; }
  HssAimCadence update(Vec3 center,u32 frame) noexcept {
    const u32 dt=frame-previous_frame;
    if (!valid || dt>2u) {
      reset(); valid=true; previous=center; previous_frame=frame;
      return mode;
    }
    if (!dt) return mode;
    const Vec3 step=center-previous;
    const f32 d2=step.len_sq();
    lead={};
    // Predict one frame only after two consecutive smooth one-frame steps.
    // No lead on reversal, sudden acceleration, dropped frames or huge moves.
    if (dt==1u && velocity_valid && d2>=0.005f*0.005f && d2<=0.05f*0.05f &&
        step.dot(velocity)>0.0f &&
        dist_sq(step,velocity)<=std::max(0.005f*0.005f,d2*0.35f*0.35f))
      lead=step;
    velocity=step;
    velocity_valid=dt==1u && step.bounded(0.1f);
    previous=center; previous_frame=frame;
    constexpr f32 slow=0.0015f,fast=0.005f;
    const f32 d=f32(dt);
    const auto observed=d2>=fast*fast*d*d?HssAimCadence::Fast:
        d2>=slow*slow*d*d?HssAimCadence::Moving:HssAimCadence::Steady;
    if (u8(observed)>=u8(mode)) {
      mode=observed; calmer=0;
    } else if ((calmer+=u8(dt))>=3u) {
      mode=observed; calmer=0;
    }
    return mode;
  }
};

// Arrival-frame centre must still be close to the actually tested centre.
inline bool hss_aim_spatial_fresh(u32 frame,u32 requested,Vec3 current,Vec3 tested,
                                  f32 max_drift,f32 lead) noexcept {
  return frame-requested<=(lead>0?2u:8u) &&
      dist_sq(current,tested)<=max_drift*max_drift;
}

// Outcome bits for confirmed nearby disagreements (not probabilities).
inline constexpr u8 kHssAimMissBit=1, kHssAimClankBit=2, kHssAimSuccessBit=4;
constexpr u8 hss_aim_outcome_bit(HssAimContact nominal) noexcept {
  switch(nominal) {
    case HssAimContact::Miss: return kHssAimMissBit;
    case HssAimContact::Clank: return kHssAimClankBit;
    case HssAimContact::Hookable: return kHssAimSuccessBit;
    default: return 0;
  }
}
struct HssAimStabilityResult {
  u8 tested=0, matching=0, miss=0, clank=0, hookable=0, unknown=0;
  HssAimContact nominal=HssAimContact::Unknown;
  // Even an incomplete window proves disagreement if two known
  // outcomes were observed. Unknown samples never create a boundary
  // or a confident label. The caller must enforce freshness and drift.
  constexpr u8 boundary_mask(HssAimContact guarded) const noexcept {
    if (!tested || hss_ordered_aim_nominal(guarded)!=nominal) return 0;
    u8 mask=hss_aim_outcome_bit(nominal);
    if (!mask) return 0;
    if (miss) mask|=kHssAimMissBit;
    if (clank) mask|=kHssAimClankBit;
    if (hookable) mask|=kHssAimSuccessBit;
    return (mask&(mask-1))?mask:0;
  }
  HssAimContact display(HssAimContact guarded) const noexcept {
    if (tested!=6 || matching!=6 || hss_ordered_aim_nominal(guarded)!=nominal) return guarded;
    switch(guarded) {
      case HssAimContact::Miss:
      case HssAimContact::Near: return HssAimContact::SampledMiss;
      case HssAimContact::Clank:
      case HssAimContact::NearClank: return HssAimContact::SampledClank;
      case HssAimContact::Hookable:
      case HssAimContact::NearHookable: return HssAimContact::SampledHookable;
      default: return guarded;
    }
  }
};

// A new batch per native update. Every offset shares the exact central
// request, and no probe from an older request can contribute to consensus.
inline constexpr u8 kHssAimProbesPerTick=6;
struct HssAimBatch {
  Vec3 anchor{};
  f32 h=0,v=0;
  HssAimStabilityResult samples{};

  bool begin(const HssOverlapRequest& req,HssAimContact guarded) noexcept {
    *this={};
    const auto n=hss_ordered_aim_nominal(guarded);
    if (req.verify_stored_point || !req.valid() ||
        n==HssAimContact::Unknown || req.aim_uncertainty<=0) return false;
    anchor=req.center;
    samples.nominal=n;
    const f32 blend=std::clamp((req.aim_uncertainty-0.025f)/0.065f,0.0f,1.0f);
    h=0.025f+0.010f*blend;
    v=0.025f+0.035f*blend;
    return true;
  }
  std::optional<Vec3> next_point() const noexcept {
    if (samples.nominal==HssAimContact::Unknown || samples.tested>=kHssAimProbesPerTick)
      return std::nullopt;
    const Vec3 offsets[]={{0,v,0},{0,-v,0},{h,0,0},{-h,0,0},{0,0,h},{0,0,-h}};
    return anchor+offsets[samples.tested];
  }
  void record(HssAimContact outcome) noexcept {
    if (!next_point()) return;
    ++samples.tested;
    if (outcome==samples.nominal) ++samples.matching;
    switch(outcome) {
      case HssAimContact::Miss: ++samples.miss; break;
      case HssAimContact::Clank: ++samples.clank; break;
      case HssAimContact::Hookable: ++samples.hookable; break;
      default: ++samples.unknown; break;
    }
  }
};

} // namespace gz::game
