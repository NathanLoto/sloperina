#include "game/hss_native_predictor.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstring>

#include "game/env.hpp"
#include "game/hss_native_pipeline.hpp"
#include "game/hss_aim_stability.hpp"
#include "game/patch_abi.hpp"
#include "game/offsets.hpp"
#include "platform/log.hpp"

namespace gz::game {
namespace {

// First four records in each native collector are enough to correlate
// shape keys and multiple hits around an edge. Counts remain uncapped.
constexpr usize kMaxHits = 4;
struct RawHit {
  std::array<u32, 3> normal{};
  std::array<u64, 4> pos_distance{};
  std::array<u32, 2> keys{};
  bool operator==(const RawHit&) const noexcept = default;
};
struct Event {
  u32 route = 0, frame = 0, mode = 0, weapon = 0;
  uptr set = 0, target = 0, caller = 0;
  uptr shape = 0, shape_data = 0;
  std::array<u32, 16> world_query{}, world_transform{};
  std::array<f32, 3> start{}, end{};
  std::array<u64, 3> local_start{}, local_delta{};
  std::array<i32, 2> counts{};
  std::array<u32, 2> copied{};
  std::array<std::array<RawHit, kMaxHits>, 2> hits{};
  uptr collector_vt = 0;
  std::array<u32, kMaxHits> body_ids{}, body_flags{};
  i32 status_count = 0;
  u32 capacity = 0;
  bool have_endpoints = false;
  // All-hit events are independent from the four-record passive samples.
  std::array<HssHitBytes,kHssAllCapacity> all_hits{};
  u32 all_count=0;
  bool all_truncated=false;
  HssMissGuard miss_guard=HssMissGuard::NotRun;
  u32 guard_count=0;
  HssOverlapRequest request{};  // populated only for prediction/verification events
  uptr hook_body=0,hook_actor=0,link_actor=0,bullet=0;
  u32 epoch=0;
  std::array<HssMaterialHit,kHssAllCapacity> materials{};
  std::array<u32,kHssAllCapacity> wrapper_types{};
  std::array<u8,kHssAllCapacity> mesh_raw_type_plus_one{};
  std::array<HssMeshMaterialTrace,kHssAllCapacity> mesh_material_traces{};
  std::array<std::array<u32,4>,kHssAllCapacity> material_words{};
  // Copied selector result only: no native body or shape pointers.
  std::optional<HssOrderedPipelineResult> ordered_result{};
  HssAimStabilityResult aim_stability{};
  const char* aim_batch=nullptr;
  u32 stability_generation=0;

};

constexpr usize kCapacity = 24;
std::array<Event, kCapacity> events{};
usize used = 0;
std::atomic_flag queue_lock = ATOMIC_FLAG_INIT;
std::array<std::atomic<uptr>, 2> watched{}, worlds{};
std::array<std::atomic<u32>, 2> last_world_sample{};
std::atomic<uptr> native_base{0}, watched_bullet{0}, watched_body{0}, watched_actor{0}, watched_link{0};
// Serialize binding reads/writes without blocking a native callback.
std::atomic_flag filter_lock=ATOMIC_FLAG_INIT;
HssFilterBinding filter_binding{};
std::atomic<u32> filter_epoch{0};
std::atomic<u32> published_binding_epoch{~0u};
u32 binding_epoch=0;
std::atomic<u32> filter_captures{0}, filter_calls{0}, filter_mismatch{0};
u32 last_filter_captures=0;
std::array<std::atomic<u32>, 2> calls{}, matched{};
std::atomic<u32> dropped{0}, sampled_frame{0};
std::atomic<bool> overlap_abi_ready{false}, material_abi_ready{false}, overlap_requested{false};
std::atomic_flag request_lock = ATOMIC_FLAG_INIT, overlap_running = ATOMIC_FLAG_INIT;
#if defined(__aarch64__)
std::atomic<bool> ordered_query_faulted{false};
// Only accessed while overlap_running is held. BSS, not native
// callback stack, and no initialized collector is moved.
constinit HssOrderedWorkspace ordered_workspace{};
// Only accessed while overlap_running is held, just like ordered_cache.
struct AimAttempt { u32 frame=0, generation=0, epoch=0; };
std::optional<AimAttempt> last_aim_attempt{};
struct OrderedQueryCache {
  u32 frame=~0u,epoch=~0u;
  bool verify_stored_point=false;
  Vec3 center{};
  std::optional<HssOrderedPipelineResult> value{};
} ordered_cache{};

#endif
HssOverlapRequest overlap_request{};
std::atomic<u32> stability_generation{0};
// Main-thread request history; the callback receives cadence by value.
HssAimMotionTracker aim_motion{};
// Protected by request_lock, just like overlap_request. Do not label
// a copy of the prior request with a newly incremented generation.
u32 overlap_request_generation=0;
std::array<std::atomic<u32>, 2> last_overlap_frame{};
std::array<std::atomic<u32>, 2> last_actual_frame{~0u,~0u};
std::atomic<u32> overlap_calls{0}, overlap_completed{0}, overlap_failed{0};
static_assert(std::atomic<uptr>::is_always_lock_free);
static_assert(std::atomic<u32>::is_always_lock_free);

// Main thread only.
std::array<uptr, 2> slots{};
bool installed = false;
bool armed = false;
std::atomic<bool> diagnostic_logging{false};  // read by native physics callbacks
std::atomic<bool> rejected_body_logging{false};
struct MotionLogSlot {u64 id=0;u32 epoch=0,frame=0;};
std::array<MotionLogSlot,8> motion_log_slots{}; // main thread only
MotionLogSlot tolerated_log_slot{};

u32 last_summary = 0;
u32 suppressed = 0, limited = 0;
u32 budget_frame = 0, budget_used = 0;
// Main-thread-only history; no live pointers are ever dereferenced here.
struct Recent {
  u64 key = 0;
  u32 frame = 0;
  bool valid = false;
};
std::array<Recent, 64> recent{};
usize recent_next = 0;
std::array<uptr, 2> last_sets{}, last_worlds{};
u32 world_checked_frame = 0;
struct AimResult {
  u32 frame=0,epoch=0;
  uptr bullet=0,world=0;
  Vec3 center{};
  HssAimContact contact=HssAimContact::Unknown;
  u32 stability_generation=0;
  u8 boundary_mask=0;
  f32 lead=0;
  HssAimContact guarded=HssAimContact::Unknown;
  HssAimStabilityResult samples{};
  const char* batch="none";
  u32 native_frame=0;
};
std::optional<AimResult> last_aim_result;
struct AimFreshStats {
  u32 frames=0, missing=0, identity=0, spatial=0, spatial_lead=0,
      accepted=0, accepted_lead=0, unknown=0;
};
AimFreshStats aim_fresh_stats{};
constexpr u32 kHssMaterialLookup=0x484540u;
using MaterialLookup=uptr(*)(uptr,const u32*) noexcept;


template<typename T>
T native_read(uptr p) noexcept {
  T value{};
  std::memcpy(&value, reinterpret_cast<const void*>(p), sizeof(T));
  return value;
}

// Match the live contact set by address. Never dereference saved identities.
bool watched_weapon(uptr set, u32& weapon) noexcept {
  if (!set) return false;
  if (set == watched[1].load(std::memory_order_acquire)) {
    weapon = 1;
    return true;
  }
  if (set == watched[0].load(std::memory_order_acquire)) {
    weapon = 0;
    return true;
  }
  return false;
}

Event* reserve(u32 route, uptr set, u32 weapon) noexcept {
  if (route < matched.size()) matched[route].fetch_add(1, std::memory_order_relaxed);
  if (queue_lock.test_and_set(std::memory_order_acquire)) {
    dropped.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (used == events.size()) {
    queue_lock.clear(std::memory_order_release);
    dropped.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  auto& e = events[used++];
  e = Event{};
  e.route = route;
  e.frame = sampled_frame.load(std::memory_order_relaxed);
  e.weapon = weapon;
  e.set = set;
  return &e;
}

void publish() noexcept {
  queue_lock.clear(std::memory_order_release);
}

// Stationary-target route 0, immediately after the call to 0x16F18E8
// and before cleanup/record conversion. The native frame owns the input
// structure and two collectors for this invocation. All offsets below
// were verified against the executable's code that initializes/reads them.
void observe_geometry(uptr sp, uptr target) noexcept {
  calls[0].fetch_add(1, std::memory_order_relaxed);
  if (!sp) return;
  const uptr narrow = native_read<uptr>(sp + 0x90);
  if (!narrow) return;
  const uptr set = native_read<uptr>(narrow + 8);
  u32 weapon = 0;
  if (!watched_weapon(set, weapon)) return;
  // Genuine mode-0 (stationary-target) narrow query, not a cloned wrapper.
  // In 0x39caf30 narrow[0] is passed to 0x39cdc80, which sets mode 4
  // and stores the bullet as its user context. Capture identities only.
  if (weapon==1 && !filter_lock.test_and_set(std::memory_order_acquire)) {
    const auto epoch=filter_epoch.load(std::memory_order_acquire);
    const auto bullet=watched_bullet.load(std::memory_order_acquire);
    const auto q=native_read<std::array<u8,0x38>>(sp+0xf80);
    const auto b=hss_capture_filter(q,bullet,set,native_read<uptr>(narrow));
    if (b.bullet && set==watched[1].load(std::memory_order_acquire) &&
        epoch==filter_epoch.load(std::memory_order_acquire)) {
      if (binding_epoch!=epoch || !filter_binding.matches(q,bullet,set)) {
        filter_binding=b;
        binding_epoch=epoch;
        published_binding_epoch.store(epoch,std::memory_order_release);
        filter_captures.fetch_add(1,std::memory_order_relaxed);
      }
    }
    filter_lock.clear(std::memory_order_release);
  }
  if (!diagnostic_logging.load(std::memory_order_relaxed)) return;
  auto* e = reserve(0, set, weapon);
  if (!e) return;
  e->target = target;
  // Retain non-owning values for diagnosing why the guard did/didn't bind.
  e->world_query = native_read<decltype(e->world_query)>(sp+0xf80);
  e->caller = native_read<uptr>(narrow);
  e->shape = native_read<uptr>(narrow + 0x10);
  e->shape_data = native_read<uptr>(sp + 0xfa8);
  const uptr start = native_read<uptr>(narrow + 0x20);
  const uptr end = native_read<uptr>(narrow + 0x28);
  e->have_endpoints = start && end;
  if (e->have_endpoints) {
    e->start = native_read<decltype(e->start)>(start);
    e->end = native_read<decltype(e->end)>(end);
  }
  e->local_start = native_read<decltype(e->local_start)>(sp + 0xfc0);
  e->local_delta = native_read<decltype(e->local_delta)>(sp + 0xfe0);
  // Both collectors are initialized in route 0. Native conversion loops
  // use count at +0xc, array at +0x20, record stride 0xa0, position and
  // distance as doubles at +0x10/+0x28, and shape keys +0x40/+0x68.
  const u32 offsets[] = {0x8e0, 0x240};
  for (usize c = 0; c < 2; ++c) {
    const uptr collector = sp + offsets[c];
    const i32 count = native_read<i32>(collector + 0xc);
    e->counts[c] = count;
    if (count <= 0 || count > 1024) continue;
    const uptr records = native_read<uptr>(collector + 0x20);
    if (!records || (records & 7)) continue;
    const usize n = static_cast<usize>(count) < kMaxHits ? static_cast<usize>(count) : kMaxHits;
    for (usize i = 0; i < n; ++i) {
      const uptr p = records + 0xa0 * i;
      auto& h = e->hits[c][i];
      h.normal = native_read<decltype(h.normal)>(p);
      h.pos_distance = native_read<decltype(h.pos_distance)>(p + 0x10);
      h.keys = {native_read<u32>(p + 0x40), native_read<u32>(p + 0x68)};
    }
    e->copied[c] = static_cast<u32>(n);
  }
  publish();
}

// Independent overlap, also used for the nearby-surface confidence check.
// The callback runs synchronously in
// the existing world wrapper BEFORE the game releases its lock. All inputs
// other than the still-live original filter context are private stack data.
// Resolve a private world's record while still under the native physics
// lock, using both the current live body-table ID and raw owner pointer.
#if defined(__aarch64__)
struct LockedHitOwner {
  HssHitKind kind=HssHitKind::Unresolved;
  uptr owner=0;
};
struct LockedOwnerReader {
  platform::SafeMem mem{};
  const Event& e;
  u32 cap=0;
  uptr blocks=0;
  explicit LockedOwnerReader(const Event& ev) noexcept : e(ev) {
    if (e.set!=worlds[0].load(std::memory_order_acquire)) return;
    cap=game::read_or<u32>(&mem,e.set+0x130,0u);
    blocks=ptr(e.set+0x48);
  }
  uptr ptr(uptr p) noexcept { return game::read_ptr(&mem,p); }
  LockedHitOwner resolve(const u8* r,uptr base) noexcept {
    const u32 id=load_le<u32>(r+0x58), idx=id&0xffffffu;
    if (!blocks || idx==0xffffffu || idx>=cap) return {};
    const uptr block=ptr(blocks+usize(idx/42u)*sizeof(uptr));
    if (!block) return {};
    const uptr body=block+usize(idx%42u)*0xc0u;
    if (game::read_or<u32>(&mem,body+0x58,~0u)!=id) return {};
    const uptr owner=ptr(body+0xb8);
    if (!owner) return {};
    // Water-volume collector records use a different raw owner pointer.
    // For this one narrow exception, verify the current full body identity
    // instead, plus the observed zero key and the material/shape signature.
    if (load_le<u32>(r+0x68)==0 &&
        hss_read_water_volume(mem,base,owner)==HssWaterVolume::Verified) {
      const uptr identity=ptr(owner+0x78);
      if (identity && u32(game::read_or<u64>(&mem,identity+8,~u64{0}))==id)
        return {HssHitKind::WaterVolume,owner};
      return {};
    }
    if (owner!=load_le<uptr>(r+0x78)) return {};
    const uptr holder=ptr(owner+0x108);
    const uptr actor=holder?ptr(holder+8):0;
    if ((e.hook_body && owner==e.hook_body) ||
        (e.hook_actor && actor==e.hook_actor) || (e.link_actor && actor==e.link_actor))
      return {HssHitKind::Self,owner};
    return {HssHitKind::Other,owner};
  }
};
#endif

// Native target metadata is copied into the event, never retained as a
// live pointer after the world lock is released.
void decode_materials(Event& e,uptr base) noexcept {
#if defined(__aarch64__)
  LockedOwnerReader reader(e);
  const auto ptr=[&](uptr p) { return reader.ptr(p); };
  for (u32 i=0;i<e.all_count;++i) {
    const auto* r=e.all_hits[i].data();
    auto& m=e.materials[i];
    m.body=load_le<u32>(r+0x58);
    const auto resolved=reader.resolve(r,base);
    m.kind=resolved.kind;
    if (resolved.kind!=HssHitKind::Other) continue;
    const uptr owner=resolved.owner;
    if (!material_abi_ready.load(std::memory_order_acquire)) continue;
    const uptr wrapper=ptr(owner+0x28), vt=wrapper?ptr(wrapper):0;
    if (vt<base+0x3be7000u || vt>=base+0x4cd0000u) continue;
    const uptr type=ptr(vt+0x10);
    if (type<base || type>=base+0x3be6850u) continue;
    e.wrapper_types[i]=u32(type-base);
    const auto ref=hss_read_native_shape(reader.mem,base,wrapper);
    if (!ref) continue;
    if (ref->mesh_candidate) {
      const auto raw_type=reader.mem.read<u8>(ref->shape+0x18);
      if (raw_type.has_value() && raw_type.value()<255)
        e.mesh_raw_type_plus_one[i]=u8(raw_type.value()+1);
    }
    const u32 key=load_le<u32>(r+0x68);
    const auto words=hss_read_material_record(reader.mem,
        reinterpret_cast<MaterialLookup>(base+kHssMaterialLookup),*ref,key,&e.mesh_material_traces[i]);
    if (!words) continue;
    e.material_words[i]=*words;
    m.flags=(*words)[3];
  }
#else
  (void)e; (void)base;
#endif
}

// The inflated shape answers only "is some external surface nearby?".
HssMissGuard classify_guard(const Event& e,const HssOverlapResult& guard,uptr base) noexcept {
  if (guard.status!=HssOverlapResult::Status::Complete || guard.truncated)
    return HssMissGuard::Unresolved;
#if defined(__aarch64__)
  LockedOwnerReader reader(e);
  bool external=false;
  for (i32 i=0;i<guard.count;++i) {
    const auto owner=reader.resolve(guard.all[i].data(),base);
    if (owner.kind==HssHitKind::Unresolved) return HssMissGuard::Unresolved;
    external |= owner.kind==HssHitKind::Other;
  }
  return external?HssMissGuard::NearSurface:HssMissGuard::Clear;
#else
  (void)e; (void)base;
  return HssMissGuard::Unresolved;
#endif
}

void try_overlap(uptr world, uptr query, u32 index, u32 frame, uptr base) noexcept {
  if (index != 0 || !overlap_abi_ready.load(std::memory_order_acquire) ||
      !overlap_requested.load(std::memory_order_acquire) ||
      !watched[1].load(std::memory_order_acquire)) return;
  if (request_lock.test_and_set(std::memory_order_acquire)) return;
  const auto req = overlap_request;
#if defined(__aarch64__)
  const u32 generation=overlap_request_generation;
#endif
  request_lock.clear(std::memory_order_release);
#if defined(__aarch64__)
  if (generation!=stability_generation.load(std::memory_order_acquire)) return;
#endif
  if (frame - req.frame > (req.verify_stored_point ? 20u : 2u) || !req.valid()) return;
  if (overlap_running.test_and_set(std::memory_order_acquire)) return;
  struct Unlock { ~Unlock() { overlap_running.clear(std::memory_order_release); } } unlock;
  if (!overlap_requested.load(std::memory_order_acquire)) return;
  const u32 last = last_overlap_frame[index].load(std::memory_order_relaxed);
  const u32 aim_interval=hss_aim_interval(req.aim_cadence);
  if (!hss_overlap_due(req,frame,last,last_actual_frame[index].load(std::memory_order_relaxed),aim_interval)) return;
  // The live world vtable was validated on the main thread; recheck this
  // exact object's method before invoking it in the locked frame.
  const uptr world_vt = native_read<uptr>(world);
  if (!world_vt || native_read<uptr>(world_vt+0x460u) != base+kHssWorldClosest) return;
  const auto q = native_read<std::array<u8,0x38>>(query);
  // Never dereference the original query shape; it is deliberately replaced.
  bool published=false;
  const auto run = [&](const HssFilterBinding& verified, u32 verified_epoch) noexcept {
    const uptr context=verified.bullet;
    const auto result = hss_run_private_overlap(
        reinterpret_cast<HssCapsuleCtor>(base+kHssCapsuleCtor),
        reinterpret_cast<HssWorldClosest>(base+kHssWorldClosest),world,
        base+kHssCapsuleVt,base+kHssClosestVt,q,req,0.0f,context,base+kHssAllVt);
    if (result.status == HssOverlapResult::Status::Incompatible) return result;
    overlap_calls.fetch_add(1,std::memory_order_relaxed);
    filter_calls.fetch_add(1,std::memory_order_relaxed);
    if (result.status == HssOverlapResult::Status::Complete)
      overlap_completed.fetch_add(1,std::memory_order_relaxed);
    else {
      overlap_failed.fetch_add(1,std::memory_order_relaxed);
      overlap_abi_ready.store(false,std::memory_order_release);
    }
    // Use the same native ordered query for aiming and exact-point diagnostics.
    // Both run inside the existing synchronized physics callback.
    std::optional<HssOrderedPipelineResult> ordered{};
#if defined(__aarch64__)
    const bool cached=ordered_cache.frame==req.frame && ordered_cache.epoch==verified_epoch &&
        ordered_cache.verify_stored_point==req.verify_stored_point && dist_sq(ordered_cache.center,req.center)==0 &&
        ordered_cache.value.has_value();
    if (result.status==HssOverlapResult::Status::Complete &&
        material_abi_ready.load(std::memory_order_acquire) &&
        (!ordered_query_faulted.load(std::memory_order_acquire) || cached) &&
        verified_epoch==filter_epoch.load(std::memory_order_acquire) &&
        verified.matches(q,watched_bullet.load(std::memory_order_acquire),
            watched[1].load(std::memory_order_acquire))) {
      // If queue reservation fails, retry publishing this *copied*
      // result, never retry the native call for the same frame/epoch.
      if (!cached) {
        ordered_cache.frame=req.frame; ordered_cache.epoch=verified_epoch;
        ordered_cache.verify_stored_point=req.verify_stored_point; ordered_cache.center=req.center;
        HssOrderedPipelineResult r{};
        u8 stack_marker=0;
        const uptr mark=reinterpret_cast<uptr>(&stack_marker);
        const auto region=platform::region_at(mark);
        const auto room=region?hss_query_stack_headroom(*region,mark):std::nullopt;
        if (!room || *room<kHssStackReserve) {
          r.status=HssPipelineStatus::StackUnavailable;
          r.gate=room?HssPipelineGate::StackBudget:HssPipelineGate::StackRegion;
          r.stack_headroom=room.value_or(0);
        } else {
          platform::SafeMem mem{};
          r=hss_run_bound_ordered_pipeline(mem,base,world,verified,q,req,ordered_workspace,
                                           rejected_body_logging.load(std::memory_order_relaxed),&result);
          r.stack_headroom=*room;
        }
        ordered_cache.value=r;
      }
      ordered=ordered_cache.value;
      if (ordered->status==HssPipelineStatus::BodyQueryFailed ||
          ordered->status==HssPipelineStatus::NarrowFailed ||
          ordered->status==HssPipelineStatus::InvalidPair ||
          ordered->gate==HssPipelineGate::IdentityChanged)
        ordered_query_faulted.store(true,std::memory_order_release);
    }
#endif
    auto* e=reserve(2, world,index);
    if (!e) return result;
    e->frame=frame;
    e->ordered_result=ordered;
    e->mode=static_cast<u32>(result.status);
    e->request=req;
    e->world_query[5]=4u; // the verified Hookshot filter, not the mode-1 control
#if defined(__aarch64__)
    e->stability_generation=generation;
#endif
    e->counts[0]=result.count;
    // Log the original filter's non-pointer words for family comparison, not
    // unverified interpretations or dangling filter pointers.
    e->world_query[8]=load_le<u32>(q.data()+0x20);
    e->world_query[9]=load_le<u32>(q.data()+0x24);
    e->world_query[13]=load_le<u32>(q.data()+0x34);
    if (result.status==HssOverlapResult::Status::Complete) {
      e->all_count=static_cast<u32>(result.count);
      e->all_truncated=result.truncated;
      e->all_hits=result.all;
      e->hook_body=watched_body.load(std::memory_order_acquire);
      e->hook_actor=watched_actor.load(std::memory_order_acquire);
      e->link_actor=watched_link.load(std::memory_order_acquire);
      e->bullet=context;
      e->epoch=verified_epoch;
      decode_materials(*e,base);
      if (ordered) {
        ordered->agreed_stationary_clank=hss_confirm_stationary_clank(*ordered,
            std::span<const HssHitBytes>{e->all_hits.data(),e->all_count},
            std::span<const HssMaterialHit>{e->materials.data(),e->all_count},
            e->all_truncated,req.verify_stored_point);
        // Keep this approximate central contact unresolved for the
        // six-point batch: no independent overlap verifies the offsets.
        if (ordered->agreed_stationary_clank) ordered->unresolved_pair=true;
        e->ordered_result=ordered;
      }
      // The ordered winner can differ from the unordered all-hit preflight.
      // Run the nearby-surface guard for either nominal miss, not for every
      // aim frame. It is a heuristic for coordinate error, never a real hit.
      const bool preflight_miss=hss_classify_materials(
          std::span<const HssMaterialHit>{e->materials.data(),e->all_count},e->all_truncated)==HssAimContact::Miss;
      const bool ordered_miss=ordered && ordered->material_outcome()==HssAimContact::Miss;
      if (!req.verify_stored_point && (preflight_miss || ordered_miss)) {
        auto expanded=req;
        expanded.radius+=std::max(kHssOrderedAimMissGuardRadius,req.aim_uncertainty);
        if (expanded.valid()) {
          const auto guard=hss_run_private_overlap(
            reinterpret_cast<HssCapsuleCtor>(base+kHssCapsuleCtor),
            reinterpret_cast<HssWorldClosest>(base+kHssWorldClosest),world,
            base+kHssCapsuleVt,base+kHssClosestVt,q,expanded,0.0f,context,base+kHssAllVt);
          e->guard_count=u32(guard.count);
          e->miss_guard=classify_guard(*e,guard,base);
          overlap_calls.fetch_add(1,std::memory_order_relaxed);
          filter_calls.fetch_add(1,std::memory_order_relaxed);
          if (guard.status==HssOverlapResult::Status::Complete)
            overlap_completed.fetch_add(1,std::memory_order_relaxed);
          else {
            overlap_failed.fetch_add(1,std::memory_order_relaxed);
            overlap_abi_ready.store(false,std::memory_order_release);
          }
        }
      }
    }
#if defined(__aarch64__)
    // All six offsets share this one central request and the verified
    // native world lock. Never reuse an older batch or parallelize calls.
    const auto guarded=hss_ordered_aim_outcome(ordered,e->miss_guard,req.aim_uncertainty);
    HssAimBatch batch{};
    if (req.verify_stored_point) e->aim_batch="exact_point";
    else if (!ordered || ordered->unresolved_pair || ordered->status!=HssPipelineStatus::Complete)
      e->aim_batch="central_incomplete";
    else if (!overlap_abi_ready.load(std::memory_order_acquire) ||
        ordered_query_faulted.load(std::memory_order_acquire))
      e->aim_batch="native_unavailable";
    else if (verified_epoch!=filter_epoch.load(std::memory_order_acquire) ||
        !verified.matches(q,watched_bullet.load(std::memory_order_acquire),
            watched[1].load(std::memory_order_acquire)))
      e->aim_batch="identity_changed";
    else if (!batch.begin(req,guarded)) e->aim_batch="central_unknown";
    else {
      e->aim_batch="complete";
      for (u8 i=0;i<kHssAimProbesPerTick;++i) {
        if (ordered_query_faulted.load(std::memory_order_acquire) ||
            verified_epoch!=filter_epoch.load(std::memory_order_acquire) ||
            generation!=stability_generation.load(std::memory_order_acquire)) {
          e->aim_batch="identity_or_fault"; break;
        }
        const auto offset=batch.next_point();
        if (!offset) break;
        HssAimContact outcome=HssAimContact::Unknown;
        u8 stack_marker=0;
        const uptr mark=reinterpret_cast<uptr>(&stack_marker);
        const auto region=platform::region_at(mark);
        const auto room=region?hss_query_stack_headroom(*region,mark):std::nullopt;
        if (!room || *room<kHssStackReserve) {
          e->aim_batch="stack_budget"; break;
        }
        auto sample=req;
        sample.center=*offset;
        platform::SafeMem mem{};
        const auto r=hss_run_bound_ordered_pipeline(mem,base,world,verified,q,sample,ordered_workspace);
        if (!r.unresolved_pair && r.status==HssPipelineStatus::Complete)
          outcome=r.material_outcome();
        if (r.status==HssPipelineStatus::BodyQueryFailed ||
            r.status==HssPipelineStatus::NarrowFailed ||
            r.status==HssPipelineStatus::InvalidPair ||
            r.gate==HssPipelineGate::IdentityChanged)
          ordered_query_faulted.store(true,std::memory_order_release);
        batch.record(outcome);
        if (ordered_query_faulted.load(std::memory_order_acquire)) {
          e->aim_batch="native_fault"; break;
        }
      }
      e->aim_stability=batch.samples;
      if (e->aim_stability.unknown && std::string_view(e->aim_batch)=="complete")
        e->aim_batch="unknown_probe";
    }
#endif
    published=true;
    publish();
    return result;
  };
  // The mode-1 control is not the genuine Hookshot narrow filter.
  // Until a real shot binds mode 4, report unknown and do not query.
  if (!overlap_requested.load(std::memory_order_acquire) ||
      filter_lock.test_and_set(std::memory_order_acquire)) return;
  const auto binding=filter_binding;
  const auto epoch=binding_epoch;
  filter_lock.clear(std::memory_order_release);
  const auto bullet=watched_bullet.load(std::memory_order_acquire);
  const auto set=watched[1].load(std::memory_order_acquire);
  if (epoch!=filter_epoch.load(std::memory_order_acquire) ||
      !binding.matches(q,bullet,set)) {
    if (req.verify_stored_point || frame-last >= 30u) filter_mismatch.fetch_add(1,std::memory_order_relaxed);
    return;
  }
  // Bullet identity was validated on the current frame thread; the
  // native world lock is still held here. Check vtable and contact set
  // immediately before passing the context. No game fields are changed.
  if (native_read<uptr>(bullet)!=base+0x4bd2270u ||
      native_read<uptr>(bullet+0xf0u)!=set ||
      !native_read<uptr>(bullet+0xe8u) ||
      filter_epoch.load(std::memory_order_acquire)!=epoch ||
      !overlap_requested.load(std::memory_order_acquire)) return;
#if defined(__aarch64__)
  if (!req.verify_stored_point) {
    if (last_aim_attempt && last_aim_attempt->frame==req.frame &&
        last_aim_attempt->generation==generation && last_aim_attempt->epoch==epoch)
      return;
  }
#endif
  const auto exact=run(binding,epoch);
  if (exact.status!=HssOverlapResult::Status::Incompatible) {
    if (req.verify_stored_point) {
      // Queue contention must not consume the one allowed exact-point sample.
      if (published) last_actual_frame[index].store(req.frame,std::memory_order_relaxed);
    } else {
      last_overlap_frame[index].store(frame,std::memory_order_relaxed);
#if defined(__aarch64__)
      last_aim_attempt=AimAttempt{req.frame,generation,epoch};
#endif
    }
  }
}

// Observe the known native wrapper immediately after its world query,
// before releasing the native world lock or disposing the collector.
// Two collector layouts were verified from their reset and add-hit methods.
// Read only recognized collector layouts. The separate opt-in private
// query runs here while the original wrapper still holds its world lock.
void observe_world(uptr sp, uptr world, uptr collector) noexcept {
  calls[1].fetch_add(1, std::memory_order_relaxed);
  if (!sp || !world || !collector) return;
  if (!watched[0].load(std::memory_order_acquire) &&
      !watched[1].load(std::memory_order_acquire)) return;
  u32 index = 0;
  if (world == worlds[1].load(std::memory_order_acquire)) index = 1;
  else if (world != worlds[0].load(std::memory_order_acquire)) return;
  const auto base = native_base.load(std::memory_order_acquire);
  if (!base) return;
  const uptr vt = native_read<uptr>(collector);
  if (vt != base + 0x4bed590u && vt != base + 0x4bed5e0u) return;
  const uptr query = native_read<uptr>(sp + 0x50);
  if (!query) return;
  // Sampling remains bounded, with frame-side copies only.
  const u32 frame = sampled_frame.load(std::memory_order_relaxed);
  try_overlap(world,query,index,frame,base);
  if (!diagnostic_logging.load(std::memory_order_relaxed)) return;
  u32 last = last_world_sample[index].load(std::memory_order_relaxed);
  if (frame - last < 30u ||
      !last_world_sample[index].compare_exchange_strong(last, frame, std::memory_order_relaxed)) return;
  auto* e = reserve(1, world, index);
  if (!e) return;
  e->world_query = native_read<decltype(e->world_query)>(query);
  e->world_transform = native_read<decltype(e->world_transform)>(sp + 0xac0);
  e->collector_vt = vt;
  // Native wrapper installs a live filter object at query+0x18; capture
  // its identity only. Do not dereference it: some queries use null/opaque data.
  e->status_count = native_read<i32>(collector + 0xc);
  uptr records = 0;
  if (vt == base + 0x4bed590u) {
    // All-hit wrapper: distinct array size (+c8) vs status (+c).
    records = native_read<uptr>(collector + 0xc0);
    e->counts[0] = native_read<i32>(collector + 0xc8);
    e->capacity = native_read<u32>(collector + 0xcc) & 0x7fffffffu;
  } else {
    // Closest-hit wrapper: record inline at +20, count at +c (0/1).
    records = collector + 0x20;
    e->counts[0] = e->status_count;
    e->capacity = 1;
  }
  const i32 count = e->counts[0];
  if (count > 0 && count <= 1024 && u32(count) <= e->capacity && records && !(records & 7)) {
    const usize n = static_cast<usize>(count) < kMaxHits ? static_cast<usize>(count) : kMaxHits;
    for (usize i = 0; i < n; ++i) {
      const uptr p = records + 0xa0 * i;
      auto& h = e->hits[0][i];
      h.normal = native_read<decltype(h.normal)>(p);
      h.pos_distance = native_read<decltype(h.pos_distance)>(p + 0x10);
      h.keys = {native_read<u32>(p + 0x40), native_read<u32>(p + 0x68)};
      e->body_ids[i] = native_read<u32>(p + 0x58);
      e->body_flags[i] = native_read<u32>(p + 0x60);
    }
    e->copied[0] = static_cast<u32>(n);
  }
  publish();
}

// Resolve live world pointers using the same checked chain as phive_world_ptr.
// The vtable slot is validated before enabling the world observer. Never
// dereference a saved world identity in a callback.
void validate_worlds(const GameEnv& env, bool enable) noexcept {
  std::array<uptr, 2> resolved{};
  if (enable) {
    for (u32 i = 0; i < resolved.size(); ++i) {
      const uptr w = env.follow_main(env.build->phive_mgr_ptr,
          {0, 0, 0xC0u, 0xC8u + i * 8u, 0xE0u}).value_or(0);
      const uptr vt = w ? env.read_ptr(w) : 0;
      if (vt && env.read_ptr(vt + 0x460u) == env.main_base + 0x1890668u)
        resolved[i] = w;
    }
  }
  for (usize i = 0; i < resolved.size(); ++i)
    worlds[i].store(resolved[i], std::memory_order_release);
  if (resolved != last_worlds || (enable && !armed)) {
    if (diagnostic_logging)
      platform::log_printf("HSS world: validated entity=%llx sensor=%llx (zero=unavailable)",
      (unsigned long long)resolved[0], (unsigned long long)resolved[1]);
    for (auto& f : last_world_sample)
      f.store(sampled_frame.load(std::memory_order_relaxed) - 30u, std::memory_order_relaxed);
    for (auto& f : last_overlap_frame) f.store(sampled_frame.load(std::memory_order_relaxed)-30u,std::memory_order_relaxed);
    for (auto& f : last_actual_frame) f.store(~0u,std::memory_order_relaxed);
    last_worlds = resolved;
    filter_epoch.fetch_add(1,std::memory_order_acq_rel);
  }
}

constexpr u32 branch(u32 from, u32 to) noexcept {
  return 0x14000000u | ((static_cast<u32>(static_cast<i32>(to - from) >> 2)) & 0x3FFFFFFu);
}

// Hash only initialized fields, not padding, stack addresses or record
// allocation addresses. An identical stationary contact can repeat at 60 Hz.
template<typename T>
void hash_part(u64& hash, const T& value) noexcept {
  const auto* p = reinterpret_cast<const u8*>(&value);
  for (usize i = 0; i < sizeof(T); ++i) {
    hash ^= p[i];
    hash *= 1099511628211ull;
  }
}

bool should_log(const Event& e) noexcept {
  u64 key = 14695981039346656037ull;
  hash_part(key, e.route);
  hash_part(key, e.weapon);
  hash_part(key, e.set);
  hash_part(key, e.target);
  if (e.route == 0) {
    hash_part(key, e.counts);
    hash_part(key, e.copied);
    const bool moving = e.have_endpoints && e.start != e.end;
    if (moving && e.counts[0] == 0 && e.counts[1] == 0) {
      // Preserve representative no-hit flight samples, not every step.
      hash_part(key, e.frame / 30u);
    } else {
      hash_part(key, e.start);
      hash_part(key, e.end);
      for (usize c = 0; c < 2; ++c)
        for (usize i = 0; i < e.copied[c]; ++i) {
          const auto& h = e.hits[c][i];
          hash_part(key, h.normal);
          hash_part(key, h.pos_distance);
          hash_part(key, h.keys);
        }
    }
  } else {
    hash_part(key, e.collector_vt);
    // Ignore query+18 stack identity and uninitialized padding.
    for (usize i : {usize{0},usize{1},usize{2},usize{3},usize{4},usize{5},usize{8},usize{10},usize{11},usize{12}})
      hash_part(key, e.world_query[i]);
    hash_part(key, e.world_transform);
    hash_part(key, e.counts);
    hash_part(key, e.status_count);
    for (usize i = 0; i < e.copied[0]; ++i) {
      const auto& h = e.hits[0][i];
      hash_part(key, h.normal);
      hash_part(key, h.pos_distance);
      hash_part(key, h.keys);
      hash_part(key, e.body_ids[i]);
      hash_part(key, e.body_flags[i]);
    }
  }
  for (auto& r : recent) {
    if (r.valid && r.key == key && e.frame - r.frame <= 120u) {
      r.frame = e.frame;
      ++suppressed;
      return false;
    }
  }
  // Bound disk/debug output even when many objects change every frame.
  if (e.frame - budget_frame >= 60u) {
    budget_frame = e.frame;
    budget_used = 0;
  }
  if (budget_used >= 24) {
    ++limited;
    return false;
  }
  ++budget_used;
  recent[recent_next++ % recent.size()] = Recent{key, e.frame, true};
  return true;
}

double as_double(u64 bits) noexcept { return std::bit_cast<double>(bits); }
double as_float(u32 bits) noexcept { return double(std::bit_cast<f32>(bits)); }

// Resolve only on main thread, with safe env reads and the same live entity
// world. Never assume a specific runtime body ID belongs to the Hookshot.
struct HitOwner {
  const char* kind="unresolved";
  uptr owner=0,actor=0;
  bool self=false,known=false;
};
HitOwner resolve_hit_owner(const GameEnv& env,const Event& e,u32 id) noexcept {
  HitOwner out{};
  if (e.set!=worlds[0].load(std::memory_order_acquire) || id==0xffffffffu) return out;
  const u32 index=id&0xffffffu;
  const auto cap=env.read_opt<u32>(e.set+0x130);
  if (!cap || index>=*cap || index==0xffffffu) return out;
  const auto block=env.follow(e.set,{0x48u,u32(index/42u)*u32(sizeof(uptr))}).value_or(0);
  if (!block) return out;
  const auto body=block+usize(index%42u)*0xc0u;
  if (env.read_opt<u32>(body+0x58).value_or(~0u)!=id) return out;
  out.owner=env.read_ptr(body+0xb8);
  if (!out.owner) return out;
  out.actor=env.follow(out.owner,{0x108u,8u}).value_or(0);
  out.known=true;
  if ((e.hook_body && out.owner==e.hook_body) || (e.hook_actor && out.actor==e.hook_actor)) {
    out.kind="hookshot";out.self=true;
  } else if (e.link_actor && out.actor==e.link_actor) {
    out.kind="link";out.self=true;
  } else out.kind="other";
  return out;
}

const char* motion_rejection_name(HssMotionRejection reason) noexcept {
  switch (reason) {
    case HssMotionRejection::Stationary: return "stationary";
    case HssMotionRejection::FlagsUnreadable: return "flags_unreadable";
    case HssMotionRejection::UnsupportedWorld: return "unsupported_world";
    case HssMotionRejection::LinearUnreadable: return "linear_unreadable";
    case HssMotionRejection::AngularUnreadable: return "angular_unreadable";
    case HssMotionRejection::Moving: return "moving";
  }
  return "unknown";
}

void log_rejected_motion(const Event& e) noexcept {
  if (!rejected_body_logging.load(std::memory_order_relaxed) || !e.ordered_result) return;
  const auto& r=*e.ordered_result;
  if (r.angular_tolerated && (tolerated_log_slot.id!=r.first_tolerated_body ||
      tolerated_log_slot.epoch!=e.epoch || e.frame-tolerated_log_slot.frame>=15u)) {
    tolerated_log_slot={r.first_tolerated_body,e.epoch,e.frame};
    const auto& a=r.first_tolerated_angular;
    platform::log_printf("HSS angular tolerance: requestFrame=%u id=%llx count=%u angular=%.9g,%.9g,%.9g status=%u gate=%u conflict=%u result=%s",
      unsigned(e.request.frame),(unsigned long long)r.first_tolerated_body,
      unsigned(r.angular_tolerated),double(a.x),double(a.y),double(a.z),
      unsigned(r.status),unsigned(r.gate),unsigned(r.approximate_contact),
      hss_aim_contact_name(r.material_outcome()));
    if (r.selected && r.selected->residual_mesh)
      platform::log_printf("HSS stationary contact: frame=%u id=%llx key=%08x actorRoute=%u actorKind=%d candidate=%u accepted=%u",
        unsigned(e.request.frame),(unsigned long long)r.selected->body_id,
        unsigned(r.selected->target_key),unsigned(r.selected->actor_route.route),
        int(r.selected->actor_route.kind_plus_one)-1,unsigned(r.stationary_clank_candidate),
        unsigned(r.agreed_stationary_clank));
    // Log the independent central contact and the ordered candidate,
    // including why the conservative HUD still refuses the prediction.
    for (u32 i=0;i<e.all_count && i<e.all_hits.size();++i) {
      if (e.wrapper_types[i]!=0x38020c0u) continue;
      const u32 id=e.materials[i].body;
      const u32 key=load_le<u32>(e.all_hits[i].data()+0x68);
      const auto& selected=r.selected;
      const bool same=selected && u32(selected->body_id)==id && selected->target_key==key;
      platform::log_printf("HSS mesh contact: frame=%u id=%08x key=%08x rawType=%d decoded=%u material=%08x orderedMatch=%u orderedKnown=%u orderedMaterial=%08x actorGate=%u motionGate=%u",
        unsigned(e.request.frame),unsigned(id),unsigned(key),int(e.mesh_raw_type_plus_one[i])-1,
        unsigned(e.materials[i].flags.has_value()),unsigned(e.materials[i].flags.value_or(0)),
        unsigned(same),unsigned(same && selected->target_material.has_value()),
        same?unsigned(selected->target_material.value_or(0)):0u,
        unsigned(selected && selected->deferred_actor),unsigned(r.approximate_contact));
      const auto& mt=e.mesh_material_traces[i];
      platform::log_printf("HSS mesh lookup: frame=%u id=%08x key=%08x gate=%u innerType=%d tableCount=%u",
        unsigned(e.request.frame),unsigned(id),unsigned(key),unsigned(mt.gate),
        int(mt.inner_type_plus_one)-1,unsigned(mt.table_count));
      break; // one focused record per tolerance sample
    }
  }
  for (u32 i=0;i<r.motion_copied && i<r.motion_traces.size();++i) {
    const auto& t=r.motion_traces[i];
    // At most four snapshots per second per body at 60 FPS; each new
    // identity is logged immediately. Evict the oldest of eight entries.
    MotionLogSlot* slot=&motion_log_slots[0];
    for (auto& entry:motion_log_slots) {
      if (entry.id==t.id && entry.epoch==e.epoch) {slot=&entry;break;}
      if (!entry.id || (slot->id && e.frame-entry.frame>e.frame-slot->frame)) slot=&entry;
    }
    if (slot->id==t.id && slot->epoch==e.epoch && e.frame-slot->frame<15u) continue;
    *slot={t.id,e.epoch,e.frame};
    const auto& m=t.motion;
    u32 matching=0;
    for (u32 j=0;j<e.all_count && j<e.all_hits.size();++j)
      matching+=load_le<u32>(e.all_hits[j].data()+0x58)==u32(t.id);
    platform::log_printf("HSS rejected body: requestFrame=%u executedFrame=%u phase=%s id=%llx reason=%s flagsRead=%u flags=%llx vectorOffset=%x identity=%u rejected=%u captured=%u preflightComplete=%u preflightTruncated=%u preflightMatches=%u",
      unsigned(e.request.frame),unsigned(e.frame),e.request.verify_stored_point?"ACTUAL":"AIM",
      (unsigned long long)t.id,motion_rejection_name(m.reason),unsigned(m.flags_read),(unsigned long long)m.flags,
      unsigned(m.vector_offset),unsigned(t.identity_valid),unsigned(r.motion_rejected),unsigned(r.motion_copied),
      unsigned(e.mode==3u && e.world_query[5]==4u),unsigned(e.all_truncated),unsigned(matching));
    platform::log_printf("HSS rejected motion: requestFrame=%u id=%llx linearRead=%u linear=%.9g,%.9g,%.9g angularRead=%u angular=%.9g,%.9g,%.9g",
      unsigned(e.request.frame),(unsigned long long)t.id,unsigned(m.linear_read),
      double(m.linear.x),double(m.linear.y),double(m.linear.z),unsigned(m.angular_read),
      double(m.angular.x),double(m.angular.y),double(m.angular.z));
    platform::log_printf("HSS rejected identity: requestFrame=%u id=%llx actorStatus=%u actor=%s wrapperVt=%08x shapeCandidateVt=%08x rawShapeVt=%08x posRead=%u pos=%.6f,%.6f,%.6f center=%.6f,%.6f,%.6f radius=%.6f length=%.6f",
      unsigned(e.request.frame),(unsigned long long)t.id,unsigned(t.actor_status),
      t.actor_status==3?t.actor_name.data():"unavailable",unsigned(t.wrapper_vt),unsigned(t.shape_candidate_vt),
      unsigned(t.raw_shape_vt),unsigned(t.position_read),double(t.position.x),double(t.position.y),double(t.position.z),
      double(e.request.center.x),double(e.request.center.y),double(e.request.center.z),
      double(e.request.radius),double(e.request.length));
    // Keep one compact, lossless record below the platform log line limit.
    // The words are row-major R|T, exactly as supplied to the narrow query.
    const auto& x=t.transform_words;
    platform::log_printf("HSS rejected transform: requestFrame=%u id=%llx epoch=%u read=%u rigid=%u bits=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x",
      unsigned(e.request.frame),(unsigned long long)t.id,unsigned(e.epoch),
      unsigned(t.transform_read),unsigned(t.transform_rigid),
      unsigned(x[0]),unsigned(x[1]),unsigned(x[2]),unsigned(x[3]),
      unsigned(x[4]),unsigned(x[5]),unsigned(x[6]),unsigned(x[7]),
      unsigned(x[8]),unsigned(x[9]),unsigned(x[10]),unsigned(x[11]));
    const auto& a=t.aabb_words;
    platform::log_printf("HSS rejected bounds: requestFrame=%u id=%llx read=%u raw=%08x,%08x,%08x,%08x,%08x,%08x floatCandidate=%.6f,%.6f,%.6f/%.6f,%.6f,%.6f",
      unsigned(e.request.frame),(unsigned long long)t.id,unsigned(t.aabb_read),
      unsigned(a[0]),unsigned(a[1]),unsigned(a[2]),unsigned(a[3]),unsigned(a[4]),unsigned(a[5]),
      double(std::bit_cast<f32>(a[0])),double(std::bit_cast<f32>(a[1])),double(std::bit_cast<f32>(a[2])),
      double(std::bit_cast<f32>(a[3])),double(std::bit_cast<f32>(a[4])),double(std::bit_cast<f32>(a[5])));
  }
}

// Copy the bounded queue before logging; never hold a lock during I/O.
void drain(const GameEnv& env) noexcept {
  static std::array<Event, kCapacity> local{}; // main-thread-only drain buffer
  if (queue_lock.test_and_set(std::memory_order_acquire)) return;
  const usize n = used;
  for (usize i = 0; i < n; ++i) local[i] = events[i];
  used = 0;
  queue_lock.clear(std::memory_order_release);
  for (usize i = 0; i < n; ++i) {
    const auto& e = local[i];
    // Passive samples are only for diagnostics. Route 2 also publishes
    // the result consumed by the predictor, even with logging disabled.
    if (e.route != 2 && (!diagnostic_logging || !should_log(e))) continue;
    if (!e.route) {
      platform::log_printf("HSS native: geometry weapon=%s armedFrame=%u target=%llx shape=%llx shapeData=%llx counts=%d/%d copied=%u/%u",
        e.weapon ? "hookshot" : "longshot", unsigned(e.frame), (unsigned long long)e.target,
        (unsigned long long)e.shape, (unsigned long long)e.shape_data,
        int(e.counts[0]), int(e.counts[1]), unsigned(e.copied[0]), unsigned(e.copied[1]));
      const auto& q=e.world_query;
      const uptr context=uptr(q[6]) | (uptr(q[7])<<32);
      platform::log_printf("HSS filter: genuine mode=%u contextMatchesNarrow=%u filter=%llx codec=%llx word20=%08x",
        unsigned(q[5]),unsigned(context && context==e.caller),
        (unsigned long long)(u64(q[0]) | (u64(q[1])<<32)),
        (unsigned long long)(u64(q[2]) | (u64(q[3])<<32)),unsigned(q[8]));
      if (e.have_endpoints)
        platform::log_printf("HSS native: geometry endpoints %.6f %.6f %.6f / %.6f %.6f %.6f",
          double(e.start[0]), double(e.start[1]), double(e.start[2]),
          double(e.end[0]), double(e.end[1]), double(e.end[2]));
      platform::log_printf("HSS native: geometry localStart %.6f %.6f %.6f localDelta %.6f %.6f %.6f",
        as_double(e.local_start[0]), as_double(e.local_start[1]), as_double(e.local_start[2]),
        as_double(e.local_delta[0]), as_double(e.local_delta[1]), as_double(e.local_delta[2]));
      for (usize c = 0; c < 2; ++c)
        for (usize j = 0; j < e.copied[c]; ++j) {
          const auto& h = e.hits[c][j];
          platform::log_printf("HSS native: raw hit list=%u index=%u pos %.6f %.6f %.6f distance=%.6f normal %.6f %.6f %.6f keys=%08x/%08x",
            unsigned(c), unsigned(j), as_double(h.pos_distance[0]), as_double(h.pos_distance[1]),
            as_double(h.pos_distance[2]), as_double(h.pos_distance[3]),
            as_float(h.normal[0]), as_float(h.normal[1]), as_float(h.normal[2]),
            unsigned(h.keys[0]), unsigned(h.keys[1]));
        }
    } else if (e.route == 2) {
      log_rejected_motion(e);
      if (diagnostic_logging && e.ordered_result) {
        const auto& r=*e.ordered_result;
        platform::log_printf("HSS ordered %s: requestFrame=%u executedFrame=%u bullet=%llx status=%u gate=%u selected=%u body=%llx key=%08x materialKnown=%u material=%08x result=%s",
          e.request.verify_stored_point?"shadow":"aim",unsigned(e.request.frame),unsigned(e.frame),(unsigned long long)e.bullet,unsigned(r.status),unsigned(r.gate),
          unsigned(r.selected.has_value()),(unsigned long long)(r.selected?r.selected->body_id:0),
          r.selected?unsigned(r.selected->target_key):0u,
          unsigned(r.selected && r.selected->target_material.has_value()),
          r.selected?unsigned(r.selected->target_material.value_or(0)):0u,
          hss_aim_contact_name(r.material_outcome()));
        if (e.request.verify_stored_point || r.status!=HssPipelineStatus::Complete || r.water_volumes) {
        platform::log_printf("HSS ordered stats: requestFrame=%u sort=%u cap=%u stack=%u bodyStatus=%u narrowStatus=%u bodies=%u pairs=%u rejectedCount=%u rejectedBody=%llx waterVolumes=%u",
          unsigned(e.request.frame),unsigned(r.sort_mode),unsigned(r.array_capacity),unsigned(r.stack_headroom),
          unsigned(r.body_status),unsigned(r.narrow_status),unsigned(r.bodies),unsigned(r.pairs),
          unsigned(r.rejected_count),(unsigned long long)r.rejected_body,unsigned(r.water_volumes));
        for (usize i=0;i<r.trace_count;++i) {
          const auto& t=r.traces[i];
          platform::log_printf("HSS ordered body: requestFrame=%u id=%llx detail=%u shapeVt=%08x flags=%08x first=%u second=%u firstKey=%08x angularTolerance=%u waterCheck=%u",
            unsigned(e.request.frame),(unsigned long long)t.id,unsigned(t.detail),unsigned(t.shape_vt),
            unsigned(t.flags),unsigned(t.first),unsigned(t.second),unsigned(t.first_key),unsigned(t.angular_tolerance_used),unsigned(t.water_check));
        }
        }
      }
      if (diagnostic_logging)
        platform::log_printf("HSS overlap: PRIVATE phase=%s world=%u requestFrame=%u executedFrame=%u center %.6f %.6f %.6f radius=%.6f length=%.6f margin=%.3f filterMode=%u status=%u count=%d filterWords=%08x/%08x/%08x (3=complete; diagnostic only)",
        e.request.verify_stored_point ? "ACTUAL" : "AIM", unsigned(e.weapon), unsigned(e.request.frame), unsigned(e.frame),
        double(e.request.center.x),double(e.request.center.y),double(e.request.center.z),
        double(e.request.radius),double(e.request.length),0.0,unsigned(e.world_query[5]),unsigned(e.mode),int(e.counts[0]),
        unsigned(e.world_query[8]),unsigned(e.world_query[9]),unsigned(e.world_query[13]));
      if (e.world_query[5]==4u && e.mode==3u) {
        HssAimContact pred=HssAimContact::Unknown;
        if (diagnostic_logging) {
          u32 self=0,other=0,unresolved=0;
          bool identities_agree=true;
          for (u32 j=0;j<e.all_count;++j) {
            const auto* p=e.all_hits[j].data();
            const u32 id=load_le<u32>(p+0x58);
            const auto owner=resolve_hit_owner(env,e,id);
            if (owner.self) ++self;
            else if (owner.known) ++other;
            else ++unresolved;
            const auto name=diagnostic_logging && owner.actor?env.read_cstr<48>(env.read_ptr(owner.actor+off::kActorName)):std::nullopt;
            const auto label=name?name->view():std::string_view{};
            if (diagnostic_logging)
              platform::log_printf("HSS all: hit i=%u body=%08x owner=%s actor=%.*s key=%08x dist=%.6f pos %.5f %.5f %.5f",
              unsigned(j),unsigned(id),owner.kind,int(label.size()),label.empty()?"":label.data(),
              unsigned(load_le<u32>(p+0x68)),load_le<f64>(p+0x28),
              load_le<f64>(p+0x10),load_le<f64>(p+0x18),load_le<f64>(p+0x20));
            const auto& mat=e.materials[j];
            const bool agree=(owner.self && mat.kind==HssHitKind::Self) ||
              (owner.known && !owner.self && (mat.kind==HssHitKind::Other || mat.kind==HssHitKind::WaterVolume));
            identities_agree &= agree;
            if (diagnostic_logging)
              platform::log_printf("HSS material: i=%u key=%08x lockedKind=%u wrapperType=%08x decoded=%u words=%08x/%08x/%08x/%08x agree=%u",
              unsigned(j),unsigned(load_le<u32>(p+0x68)),unsigned(mat.kind),
              unsigned(e.wrapper_types[j]),unsigned(mat.flags.has_value()),
              unsigned(e.material_words[j][0]),unsigned(e.material_words[j][1]),
              unsigned(e.material_words[j][2]),unsigned(e.material_words[j][3]),
              unsigned(agree));
          }
          if (diagnostic_logging)
            platform::log_printf("HSS all: SUMMARY phase=%s requestFrame=%u total=%u self=%u other=%u unresolved=%u truncated=%u",
            e.request.verify_stored_point?"ACTUAL":"AIM",unsigned(e.request.frame),unsigned(e.all_count),unsigned(self),
            unsigned(other),unsigned(unresolved),unsigned(e.all_truncated));
          const auto nominal=hss_classify_materials(std::span<const HssMaterialHit>{e.materials.data(),e.all_count},e.all_truncated || !identities_agree);
          pred=hss_guard_miss(nominal,e.miss_guard,e.request.verify_stored_point!=0);
          if (diagnostic_logging)
            platform::log_printf("HSS material: SUMMARY phase=%s requestFrame=%u result=%s nominal=%s missGuard=%u guardCount=%u",
            e.request.verify_stored_point?"ACTUAL":"AIM",unsigned(e.request.frame),hss_aim_contact_name(pred),
            hss_aim_contact_name(nominal),unsigned(e.miss_guard),unsigned(e.guard_count));
        }
        if (!e.request.verify_stored_point && e.bullet==watched_bullet.load(std::memory_order_acquire) &&
            e.epoch==filter_epoch.load(std::memory_order_acquire) &&
            e.set==worlds[0].load(std::memory_order_acquire)) {
          const auto guarded=hss_ordered_aim_outcome(e.ordered_result,e.miss_guard,e.request.aim_uncertainty);
          const bool fresh=e.stability_generation==stability_generation.load(std::memory_order_acquire);
          const auto display=fresh?e.aim_stability.display(guarded):guarded;
          const u8 boundary=fresh?e.aim_stability.boundary_mask(guarded):0;
          if (diagnostic_logging)
            platform::log_printf("HSS aim ordered HUD: requestFrame=%u result=%s legacy=%s guard=%u center %.6f %.6f %.6f lead=%.5f interval=%u",
              unsigned(e.request.frame),hss_aim_contact_name(display),hss_aim_contact_name(pred),
              unsigned(e.miss_guard),double(e.request.center.x),double(e.request.center.y),double(e.request.center.z),
              double(e.request.aim_lead),unsigned(hss_aim_interval(e.request.aim_cadence)));
          if (diagnostic_logging && e.aim_stability.tested) {
            const auto& samples=e.aim_stability;
            platform::log_printf("HSS aim stability: requestFrame=%u guarded=%s tested=%u matching=%u miss=%u clank=%u success=%u unknown=%u",
              unsigned(e.request.frame),hss_aim_contact_name(guarded),unsigned(samples.tested),unsigned(samples.matching),
              unsigned(samples.miss),unsigned(samples.clank),unsigned(samples.hookable),unsigned(samples.unknown));
          }
          if (diagnostic_logging && e.ordered_result) {
            const auto& r=*e.ordered_result;
            platform::log_printf("HSS aim confidence: requestFrame=%u budget=%.5f hookDepth=%.5f clankDepth=%.5f mixed=%u unresolved=%u",
                unsigned(e.request.frame),double(e.request.aim_uncertainty),double(r.hookable_depth),
                double(r.clank_depth),unsigned(r.has_hookable && r.has_clank),unsigned(r.unresolved_pair));
          }
          // Never republish a central result from an interrupted aim stream.
          if (fresh)
          last_aim_result=AimResult{u32(e.request.frame),e.epoch,e.bullet,e.set,
            e.request.center,display,e.stability_generation,boundary,e.request.aim_lead,guarded,e.aim_stability,e.aim_batch?e.aim_batch:"none",e.frame};
        }

      }
    } else {
      const auto& q = e.world_query;
      const auto& t = e.world_transform;
      const u64 shape = u64(q[10]) | (u64(q[11]) << 32);
      platform::log_printf("HSS world: closest RESULT world=%u frame=%u collector_off=%llx shape=%llx maxDist=%.6f pos %.6f %.6f %.6f count=%d status=%d capacity=%u copied=%u",
        unsigned(e.weapon), unsigned(e.frame), (unsigned long long)(e.collector_vt-env.main_base),
        (unsigned long long)shape, as_float(q[12]),
        as_float(t[12]), as_float(t[13]), as_float(t[14]), int(e.counts[0]), int(e.status_count), unsigned(e.capacity), unsigned(e.copied[0]));
      platform::log_printf("HSS world: query words %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
        unsigned(q[0]), unsigned(q[1]), unsigned(q[2]), unsigned(q[3]), unsigned(q[4]), unsigned(q[5]), unsigned(q[6]), unsigned(q[7]),
        unsigned(q[8]), unsigned(q[9]), unsigned(q[10]), unsigned(q[11]), unsigned(q[12]), unsigned(q[13]), unsigned(q[14]), unsigned(q[15]));
      platform::log_printf("HSS world: transform %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f / %.5f %.5f %.5f %.5f",
        as_float(t[0]), as_float(t[1]), as_float(t[2]), as_float(t[3]),
        as_float(t[4]), as_float(t[5]), as_float(t[6]), as_float(t[7]),
        as_float(t[8]), as_float(t[9]), as_float(t[10]), as_float(t[11]),
        as_float(t[12]), as_float(t[13]), as_float(t[14]), as_float(t[15]));
      for (usize j = 0; j < e.copied[0]; ++j) {
        const auto& h = e.hits[0][j];
        platform::log_printf("HSS world: hit index=%u pos %.6f %.6f %.6f distance=%.6f normal %.6f %.6f %.6f keys=%08x/%08x bodyWord=%08x bodyFlags=%08x",
          unsigned(j), as_double(h.pos_distance[0]), as_double(h.pos_distance[1]), as_double(h.pos_distance[2]),
          as_double(h.pos_distance[3]), as_float(h.normal[0]), as_float(h.normal[1]), as_float(h.normal[2]),
          unsigned(h.keys[0]), unsigned(h.keys[1]), unsigned(e.body_ids[j]), unsigned(e.body_flags[j]));
      }
    }
  }
}
}  // namespace

void init_hss_predictor(const GameEnv& env) noexcept {
  if (!env || env.build->revision != kHssNativeRevision) return;
  for (usize i = 0; i < 2; ++i) {
    const u32 at = env.build->cave_start + kHssNativeOffsets[i];
    const uptr site = env.main_base + kHssNativeSites[i];
    const uptr slot = env.main_base + kHssNativeSlots[i];
    if (env.read_or<u32>(site - 4) != kHssNativePrevInsn[i] ||
        env.read_or<u32>(site) != branch(kHssNativeSites[i], at) ||
        !env.mem->is_mapped(slot, sizeof(uptr), platform::MemPerm::ReadWrite) ||
        env.read_opt<uptr>(slot).value_or(1) != 0) {
      platform::log_printf("HSS native: observer %u patch/slot verification failed; disabled", unsigned(i));
      return;
    }
    slots[i] = slot;
  }
  native_base.store(env.main_base, std::memory_order_release);
  installed = true;
  const auto ptr=[&](u32 at) { return env.read_ptr(env.main_base+at); };
  const auto insn=[&](u32 at) { return env.read_or<u32>(env.main_base+at); };
  const bool overlap_ok =
    insn(kHssCapsuleCtor)==0xd503237fu &&
    insn(0x16e5184)==0x97ffe13fu && // call native convex base constructor
    insn(kHssWorldClosest)==0xd503237fu &&
    ptr(kHssClosestVt+0x18)==env.main_base+0x17d9010u &&
    ptr(kHssClosestVt+0x20)==env.main_base+0x17d9028u &&
    ptr(kHssClosestVt+0x28)==env.main_base+0x17db508u &&
    ptr(kHssClosestVt+0x30)==env.main_base+0x90450u &&
    ptr(kHssAllVt+0x18)==env.main_base+0x19604e0u &&
    ptr(kHssAllVt+0x20)==env.main_base+0x19604fcu &&
    ptr(kHssAllVt+0x28)==env.main_base+0x16e9f68u &&
    ptr(kHssAllVt+0x30)==env.main_base+0x384c18u;
  overlap_abi_ready.store(overlap_ok,std::memory_order_release);
  const bool material_ok=overlap_ok &&
    insn(kHssMaterialLookup)==0xb4001c20u && insn(kHssMaterialLookup+4)==0xd503237fu &&
    ptr(0x4c518f8)==env.main_base+0x214e50u && ptr(0x4c517a8)==env.main_base+0x216c10u &&
    ptr(0x4c51790)==env.main_base+0x216e60u && ptr(0x4c517b0)==env.main_base+0x48d1a0u &&
    ptr(0x4c51798)==env.main_base+0x48d1d0u &&
    ptr(0x4bcc908+0x10)==env.main_base+0x214e50u &&
    ptr(0x4bcc908+0x60)==env.main_base+0x248190u &&
    ptr(0x4bcbe20+0x10)==env.main_base+0x216c10u &&
    ptr(0x4bcbe20+0x60)==env.main_base+0x48d1a0u &&
    ptr(0x4bcbd60+0x10)==env.main_base+0x216e60u &&
    ptr(0x4bcbd60+0x60)==env.main_base+0x48d1d0u;
  material_abi_ready.store(material_ok,std::memory_order_release);
  platform::log_printf("HSS material: native lookup %s",material_ok?"verified":"unavailable");
  platform::log_printf("HSS overlap: private constructor/collector %s (opt-in only)", overlap_ok ? "verified" : "unavailable");
#if defined(__aarch64__)
  platform::log_printf("HSS ordered aim: native predictor %s", material_ok ? "ready" : "unavailable");
#else
  // Host tests cannot call the ARM64 game functions.
#endif
  platform::log_printf("HSS native: geometry and world closest-points result observers ready (inactive until HSS predictor)");
}

void hss_predictor_set_diagnostic_logging(bool enabled) noexcept {
  diagnostic_logging.store(enabled,std::memory_order_relaxed);
}

void hss_predictor_set_rejected_body_logging(bool enabled) noexcept {
  if (rejected_body_logging.exchange(enabled,std::memory_order_relaxed)!=enabled) {
    motion_log_slots={};
    tolerated_log_slot={};
  }
}

void hss_predictor_watch(const GameEnv& env, uptr longshot_set, uptr hookshot_set, u32 frame, uptr hookshot_bullet, uptr hookshot_body, uptr hookshot_actor, uptr link) noexcept {
  if (!installed || !env) return;
  drain(env);
#if defined(__aarch64__)
  static bool reported_fault=false;
  if (!reported_fault && ordered_query_faulted.load(std::memory_order_acquire)) {
    reported_fault=true;
    platform::log_printf("HSS native: ordered collision query faulted; predictor unavailable");
  }
#endif
  const bool enable = longshot_set || hookshot_set;
  if (!enable) hss_predictor_request(std::nullopt);
  const std::array<uptr, 2> sets{longshot_set, hookshot_set};
  const bool changed_sets = sets != last_sets;
  if (changed_sets || hookshot_bullet!=watched_bullet.load(std::memory_order_acquire)) {
    overlap_requested.store(false,std::memory_order_release);
    filter_epoch.fetch_add(1,std::memory_order_acq_rel);
    watched_bullet.store(hookshot_set?hookshot_bullet:0,std::memory_order_release);
    hss_predictor_request(std::nullopt);
    recent = {};
    recent_next = 0;
    last_sets = sets;
  }
  watched_body.store(hookshot_set?hookshot_body:0,std::memory_order_release);
  watched_actor.store(hookshot_set?hookshot_actor:0,std::memory_order_release);
  watched_link.store(hookshot_set?link:0,std::memory_order_release);
  sampled_frame.store(frame, std::memory_order_relaxed);
  watched[0].store(longshot_set, std::memory_order_release);
  watched[1].store(hookshot_set, std::memory_order_release);
  if (enable != armed || changed_sets || (enable && frame - world_checked_frame >= 60u)) {
    validate_worlds(env, enable);
    world_checked_frame = frame;
  }
  if (enable != armed) {
    const uptr fns[2] = {reinterpret_cast<uptr>(&observe_geometry),
                         reinterpret_cast<uptr>(&observe_world)};
    bool ok = true;
    for (usize i = 0; i < 2; ++i)
      if (!env.mem->write<uptr>(slots[i], enable ? fns[i] : 0) ||
          env.read_opt<uptr>(slots[i]).value_or(~uptr{0}) != (enable ? fns[i] : 0)) ok = false;
    if (!ok) {
      watched[0].store(0, std::memory_order_release);
      watched[1].store(0, std::memory_order_release);
      validate_worlds(env, false);
      for (uptr slot : slots) (void)env.mem->write<uptr>(slot, 0);
      installed = false;
      platform::log_printf("HSS native: slot write/readback failed; disabled");
      return;
    }
    armed = enable;
    if (diagnostic_logging)
      platform::log_printf("HSS native: %s longshot=%llx hookshot=%llx",
      armed ? "armed" : "disarmed", (unsigned long long)longshot_set, (unsigned long long)hookshot_set);
  }
  const auto captures=filter_captures.load(std::memory_order_relaxed);
  if (captures!=last_filter_captures) {
    const bool first=last_filter_captures==0;
    last_filter_captures=captures;
    if (diagnostic_logging || first)
      platform::log_printf("HSS filter: verified genuine narrow mode=4 binding count=%u",unsigned(captures));
  }
  if (armed && frame - last_summary >= 60) {
    last_summary = frame;
    if (diagnostic_logging)
      platform::log_printf("HSS native: totals geometry=%u/%u worldSamples=%u/%u dropped=%u repeated=%u limited=%u (geometry matched/calls; world sampled/calls)",
      unsigned(matched[0].load()), unsigned(calls[0].load()), unsigned(matched[1].load()),
      unsigned(calls[1].load()), unsigned(dropped.load()), unsigned(suppressed), unsigned(limited));
    if (aim_fresh_stats.frames) {
      const auto& s=aim_fresh_stats;
      if (diagnostic_logging)
        platform::log_printf("HSS aim freshness: frames=%u accepted=%u leadAccepted=%u missing=%u identity=%u spatialRejected=%u leadRejected=%u outcomeUnknown=%u",
          unsigned(s.frames),unsigned(s.accepted),unsigned(s.accepted_lead),unsigned(s.missing),
          unsigned(s.identity),unsigned(s.spatial),unsigned(s.spatial_lead),unsigned(s.unknown));
      aim_fresh_stats={};
    }
    if (diagnostic_logging && overlap_calls.load())
      platform::log_printf("HSS overlap: totals calls=%u completed=%u failed=%u hookMode4Calls=%u unboundOrMismatch=%u",
        unsigned(overlap_calls.load()),unsigned(overlap_completed.load()),unsigned(overlap_failed.load()),
        unsigned(filter_calls.load()),unsigned(filter_mismatch.load()));
  }
}
bool hss_predictor_available() noexcept {
#if defined(__aarch64__)
  return installed && overlap_abi_ready.load(std::memory_order_acquire) &&
      material_abi_ready.load(std::memory_order_acquire) &&
      !ordered_query_faulted.load(std::memory_order_acquire);
#else
  return false;
#endif
}
bool hss_predictor_bound() noexcept {
  return hss_predictor_available() &&
      watched_bullet.load(std::memory_order_acquire) &&
      watched[1].load(std::memory_order_acquire) &&
      worlds[0].load(std::memory_order_acquire) &&
      published_binding_epoch.load(std::memory_order_acquire)==filter_epoch.load(std::memory_order_acquire);
}
void hss_predictor_request(std::optional<HssOverlapRequest> request) noexcept {
  // Invalidate pending batches when a shot, disabled aim or scene
  // transition cancels the aim stream. Do not touch callback-owned state.
  if (!request || request->verify_stored_point || !request->valid() ||
      !overlap_abi_ready.load(std::memory_order_acquire)) {
    stability_generation.fetch_add(1,std::memory_order_acq_rel);
    aim_motion.reset();
  } else {
    request->aim_cadence=aim_motion.update(request->center,request->frame);
    if (request->aim_cadence==HssAimCadence::Fast && aim_motion.lead.len_sq()>0) {
      request->center+=aim_motion.lead;
      request->aim_lead=aim_motion.lead.length();
    }
  }
  if (!request || !request->valid() || !overlap_abi_ready.load(std::memory_order_acquire)) {
    last_aim_result.reset();
    overlap_requested.store(false,std::memory_order_release);
    return;
  }
  if (request_lock.test_and_set(std::memory_order_acquire)) return;
  overlap_request=*request;
  overlap_request_generation=stability_generation.load(std::memory_order_acquire);
  request_lock.clear(std::memory_order_release);
  overlap_requested.store(true,std::memory_order_release);
}
std::optional<HssAimContact> hss_predictor_result(u32 frame, Vec3 center, u8* boundary_mask,
    HssAimQueryTrace* trace) noexcept {
  if (boundary_mask) *boundary_mask=0;
  if (trace) {
    *trace={};
    trace->motion=aim_motion.mode;
    trace->dropped_events=dropped.load(std::memory_order_relaxed);
    if (last_aim_result) {
      const auto& r=*last_aim_result;
      trace->has_result=true;
      trace->request_frame=r.frame;
      trace->native_frame=r.native_frame;
      trace->center=r.center;
      trace->drift=dist(center,r.center);
      trace->lead=r.lead;
      trace->guarded=r.guarded;
      trace->samples=r.samples;
      trace->batch=r.batch;
    }
  }
  const auto reason=[&](const char* value) { if (trace) trace->reason=value; };
  ++aim_fresh_stats.frames;
  if (!last_aim_result || !material_abi_ready.load(std::memory_order_acquire) ||
      !overlap_abi_ready.load(std::memory_order_acquire)) {
    ++aim_fresh_stats.missing;
    reason(last_aim_result?"native_unavailable":"missing");
    return std::nullopt;
  }
  const auto& r=*last_aim_result;
#if defined(__aarch64__)
  if (ordered_query_faulted.load(std::memory_order_acquire)) {
    reason("native_fault"); return std::nullopt;
  }
#endif
  if (r.stability_generation!=stability_generation.load(std::memory_order_acquire)) {
    ++aim_fresh_stats.identity; reason("generation"); return std::nullopt;
  }
  constexpr f32 max_drift=kHssOrderedAimMaxDrift;
  if (r.epoch!=filter_epoch.load(std::memory_order_acquire) ||
      r.bullet!=watched_bullet.load(std::memory_order_acquire) ||
      r.world!=worlds[0].load(std::memory_order_acquire)) {
    ++aim_fresh_stats.identity;
    reason("identity"); return std::nullopt;
  }
  if (!hss_aim_spatial_fresh(frame,r.frame,center,r.center,max_drift,r.lead)) {
    ++aim_fresh_stats.spatial;
    if (r.lead>0) ++aim_fresh_stats.spatial_lead;
    reason(frame-r.frame>(r.lead>0?2u:8u)?"stale_age":"center_drift");
    return std::nullopt;
  }
  ++aim_fresh_stats.accepted;
  if (r.lead>0) ++aim_fresh_stats.accepted_lead;
  if (hss_ordered_aim_nominal(r.contact)==HssAimContact::Unknown) ++aim_fresh_stats.unknown;
  // The central result retains its original margin classification when
  // the stricter surrounding-batch drift requirement is not met.
  if (dist_sq(center,r.center)>0.005f*0.005f) {
    reason("consensus_drift"); return r.guarded;
  }
  if (boundary_mask) *boundary_mask=r.boundary_mask;
  reason("accepted");
  return r.contact;
}
}  // namespace gz::game
