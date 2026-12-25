#pragma once
#include "game/hss_native_overlap.hpp"

namespace gz::game {

// Six axial perturbations of a stable estimated release point. These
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
// The legacy ray predictor's Near means something different: only use
// this mapping for the native ordered result.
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
    case HssAimContact::Hookable: return "HSS aim: success";
    case HssAimContact::Clank: return "HSS aim: clank";
    case HssAimContact::Miss: return "HSS aim: miss";
    default: return "HSS aim: unknown";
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
// Lose only the extra confidence if its stricter freshness limit fails.
// The caller separately enforces the original central-position limit.
constexpr HssAimContact hss_aim_without_consensus(HssAimContact c) noexcept {
  switch(c) {
    case HssAimContact::SampledHookable: return HssAimContact::NearHookable;
    case HssAimContact::SampledClank: return HssAimContact::NearClank;
    case HssAimContact::SampledMiss: return HssAimContact::Near;
    default: return c;
  }
}

// Main-thread motion estimator. A 1.5 mm/frame threshold is chosen to
// keep six-frame travel within the existing 1 cm cache drift allowance;
// 5 mm/frame selects the one-frame cadence. The original cache drift
// limit is unchanged; very fast aim can still outrun it.
// Require three calmer game frames before slowing down. Repeated calls
// in the same game frame cannot accelerate the schedule or calm it.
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
    if (!tested || hss_uncertain_nominal(guarded)!=nominal) return 0;
    u8 mask=hss_aim_outcome_bit(nominal);
    if (!mask) return 0;
    if (miss) mask|=kHssAimMissBit;
    if (clank) mask|=kHssAimClankBit;
    if (hookable) mask|=kHssAimSuccessBit;
    return (mask&(mask-1))?mask:0;
  }
  HssAimContact display(HssAimContact guarded) const noexcept {
    if (tested!=6 || matching!=6 || hss_uncertain_nominal(guarded)!=nominal) return guarded;
    switch(guarded) {
      case HssAimContact::Near: return HssAimContact::SampledMiss;
      case HssAimContact::NearClank: return HssAimContact::SampledClank;
      case HssAimContact::NearHookable: return HssAimContact::SampledHookable;
      default: return guarded;
    }
  }
};

// At most three extra native ordered queries per existing six-frame aim tick.
inline constexpr u8 kHssAimProbesPerTick=3;
// Anchor and samples are discarded on drift, identity or class change,
// a confirmed storage query, or a gap in requests. Rolling replacement
// refreshes all six probes in two ticks during steady aiming.
struct HssAimStability {
  bool valid=false;
  Vec3 anchor{};
  f32 radius=0,length=0,budget=0;
  u32 epoch=0,generation=0,last_frame=0;
  uptr bullet=0,world=0;
  HssAimContact nominal=HssAimContact::Unknown;
  u8 mask=0,next=0,frame_count=0;
  std::array<HssAimContact,6> outcomes{};

  void reset() noexcept { *this={}; }
  std::optional<Vec3> prepare(const HssOverlapRequest& req,uptr bullet_id,uptr world_id,
      u32 identity_epoch,u32 request_generation,HssAimContact guarded) noexcept {
    const auto n=hss_uncertain_nominal(guarded);
    if (req.actual || !hss_aim_sample_offsets(req.aim_cadence) || !req.valid() || !bullet_id || !world_id ||
        n==HssAimContact::Unknown || req.aim_uncertainty<=0) {
      reset(); return std::nullopt;
    }
    if (!valid || epoch!=identity_epoch || generation!=request_generation || bullet!=bullet_id || world!=world_id ||
        nominal!=n || radius!=req.radius || length!=req.length ||
        dist_sq(anchor,req.center)>0.005f*0.005f ||
        req.aim_uncertainty-budget>0.005f || budget-req.aim_uncertainty>0.005f ||
        req.frame-last_frame>8u) {
      reset(); valid=true; anchor=req.center; radius=req.radius; length=req.length;
      budget=req.aim_uncertainty; epoch=identity_epoch; generation=request_generation; bullet=bullet_id;
      world=world_id; nominal=n;
    } else if (mask && req.frame==last_frame && frame_count>=kHssAimProbesPerTick) return std::nullopt;
    // In the two independent refined-estimator samples, vertical errors
    // dominated near steep aim. Use 2.5..3.5 cm horizontally, 2.5..6 cm
    // vertically. The original conservative guard is retained.
    const f32 blend=std::clamp((budget-0.025f)/0.065f,0.0f,1.0f);
    const f32 h=0.025f+0.010f*blend, v=0.025f+0.035f*blend;
    const Vec3 offsets[]={ {0,v,0},{0,-v,0},{h,0,0},{-h,0,0},{0,0,h},{0,0,-h} };
    return anchor+offsets[next];
  }
  void record(u32 frame,HssAimContact outcome) noexcept {
    if (!valid) return;
    if (outcome!=HssAimContact::Miss && outcome!=HssAimContact::Clank &&
        outcome!=HssAimContact::Hookable) outcome=HssAimContact::Unknown;
    if (!mask || frame!=last_frame) frame_count=0;
    ++frame_count;
    outcomes[next]=outcome;
    mask|=u8(1u<<next);
    next=u8((next+1u)%6u);
    last_frame=frame;
  }
  HssAimStabilityResult result() const noexcept {
    HssAimStabilityResult r{};
    if (!valid) return r;
    r.nominal=nominal;
    for (usize i=0;i<outcomes.size();++i) {
      if (!(mask&(1u<<i))) continue;
      ++r.tested;
      if (outcomes[i]==nominal) ++r.matching;
      switch(outcomes[i]) {
        case HssAimContact::Miss: ++r.miss; break;
        case HssAimContact::Clank: ++r.clank; break;
        case HssAimContact::Hookable: ++r.hookable; break;
        default: ++r.unknown; break;
      }
    }
    return r;
  }
};

} // namespace gz::game
