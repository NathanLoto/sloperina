#pragma once

#include "game/hss_native_narrow.hpp"
#include "game/hss_native_material.hpp"

namespace gz::game {

// Borrowed pointers: only valid in the locked query frame. Resolve the
// known one-load virtual getters without invoking arbitrary virtual code.
struct HssNativeShapeRef { uptr wrapper=0, handle=0, shape=0; bool material_verified=false; };
inline std::optional<HssNativeShapeRef> hss_read_native_shape(
    platform::IMemory& mem,uptr base,uptr wrapper) noexcept {
  if (!base || !wrapper) return std::nullopt;
  const auto read=[&](uptr p) {
    const auto v=mem.read_ptr(p); return v.has_value()?v.value():uptr{0};
  };
  const uptr vt=read(wrapper);
  // Geometry getter families verified against the hash-matched NSO's
  // concrete vtables. Only the original three material decoders are
  // eligible for the separate material lookup.
  struct Family { u32 vt,type,get,offset; bool material; };
  constexpr Family families[]={
    {0x4bcbbe0,0x4d3850,0x37fe9f0,0xe0,false},
    {0x4bcbd60,0x216e60,0x48d1d0,0xe0,true},
    {0x4bcbe20,0x216c10,0x48d1a0,0xe8,true},
    {0x4bcc060,0x3800c20,0x3800ef0,0xe8,false},
    {0x4bcc120,0x38013d0,0x48d1c0,0x110,false},
    {0x4bcc1e0,0x38020c0,0x3801f80,0x80,false},
    {0x4bcc388,0x216c20,0x3802730,0xc0,false},
    {0x4bcc448,0x3802990,0x3802c00,0xd0,false},
    {0x4bcc508,0x3802f60,0x3803160,0xc0,false},
    {0x4bcc5c8,0x38032d0,0x3803960,0x80,false},
    {0x4bcc908,0x214e50,0x248190,0x80,true},
    {0x4bcca38,0x3807a50,0x3803960,0x80,false},
    {0x4bccaf8,0x3807bc0,0x3803960,0x80,false},
    {0x4bccbb8,0x3808000,0x3803960,0x80,false},
    {0x4bcd938,0x381a300,0x381a7b0,0x80,false},
    {0x4bd1dc0,0x385fa40,0x3803960,0x80,false}
  };
  for (const auto& f:families) {
    if (vt!=base+f.vt) continue;
    if (read(vt+0x10)!=base+f.type || read(vt+0x60)!=base+f.get)
      return std::nullopt;
    // For newly supported geometry, check base slots and the exact
    // one-load getter at runtime before reading the borrowed handle.
    if (!f.material) {
      const auto load=mem.read<u32>(base+f.get);
      const auto ret=mem.read<u32>(base+f.get+4);
      if (read(vt+0x18)!=base+0x216e50 || read(vt+0x20)!=base+0x37fd1b0 ||
          read(vt+0x28)!=base+0x37fd1c0 || !load.has_value() ||
          load.value()!=(0xf9400000u | ((f.offset/8)<<10)) ||
          !ret.has_value() || ret.value()!=0xd65f03c0u)
        return std::nullopt;
    }
    const uptr handle=read(wrapper+f.offset), hvt=handle?read(handle):0;
    if (!hvt || read(hvt+0x10)!=base+0x5836e0) return std::nullopt;
    const uptr raw=read(handle+8);
    if (!raw || !read(raw)) return std::nullopt;
    return HssNativeShapeRef{wrapper,handle,raw,f.material};
  }
  return std::nullopt;
}

// Restrict the broadphase builder to the exact observed capsule,
// not an inferred shape or a widened guard. Source motion modes 0..2
// select route 0 when both target motion vectors are zero (the
// dispatcher takes the MIN at 0x39CDB10). Mode 3 bypasses this.
inline std::optional<HssNativeShapeRef> hss_read_ordered_source(
    platform::IMemory& mem,uptr base,uptr bullet,const HssOverlapRequest& req) noexcept {
  if (!bullet || !req.valid()) return std::nullopt;
  const auto wrapper=mem.read_ptr(bullet+0xe8);
  const auto motion=mem.read<u32>(bullet+0xf8);
  if (!wrapper.has_value() || !motion.has_value() || motion.value()>2) return std::nullopt;
  const auto ref=hss_read_native_shape(mem,base,wrapper.value());
  if (!ref) return std::nullopt;
  const auto vt=mem.read_ptr(ref->wrapper);
  const auto shape_vt=mem.read_ptr(ref->shape);
  const auto shape=mem.read<std::array<u8,0xb0>>(ref->shape);
  const auto scale=mem.read<f32>(ref->wrapper+0x10);
  const auto a=mem.read<Vec3>(ref->wrapper+0xc0);
  const auto b=mem.read<Vec3>(ref->wrapper+0xcc);
  const auto r=mem.read<f32>(ref->wrapper+0xd8);
  if (!vt.has_value() || vt.value()!=base+0x4bcbd60 ||
      !shape_vt.has_value() || shape_vt.value()!=base+kHssCapsuleVt ||
      !shape.has_value() || !scale.has_value() || scale.value()!=1.0f ||
      !a.has_value() || !b.has_value() || !r.has_value() || r.value()!=req.radius)
    return std::nullopt;
  const auto cap=decode_hss_native_capsule(shape.value());
  const auto endpoint=[&](Vec3 rear,Vec3 front) {
    return rear.x==0 && rear.y==0 && rear.z==0 &&
        front.x==0 && front.y==0 && front.z==req.length;
  };
  const auto exact=[&](Vec3 x,Vec3 y) {return endpoint(x,y)||endpoint(y,x);};
  if (!cap || cap->radius!=req.radius || !exact(cap->a,cap->b) ||
      !exact(a.value(),b.value())) return std::nullopt;
  return ref;
}

struct HssOrderedRoute { u32 sort_mode=0; usize capacity=0; };
inline std::optional<HssOrderedRoute> hss_read_ordered_route(
    platform::IMemory& mem,uptr bullet,uptr set) noexcept {
  if (!bullet || !set) return std::nullopt;
  const auto current=mem.read_ptr(bullet+0xf0);
  const auto sort=mem.read<u32>(set+0xc0);
  const auto cap=mem.read<u32>(set+0x20);
  const auto count=mem.read<u32>(set+8);
  const auto mode=mem.read<u32>(set+0xa0);
  if (!current.has_value() || current.value()!=set || !sort.has_value() ||
      (sort.value()!=0 && sort.value()!=3) || !cap.has_value() ||
      !count.has_value() || !cap.value() || count.value()>cap.value() ||
      !mode.has_value() || mode.value()!=1)
    return std::nullopt;
  return HssOrderedRoute{sort.value(),cap.value()};
}

// Derive the stationary-vs-moving target dispatch from the same two
// vector accessors as the native broadphase (0x3859B70, 0x3859B40).
inline bool hss_native_stationary_target(platform::IMemory& mem,uptr wrapper) noexcept {
  const auto flags=mem.read<u64>(wrapper+0x70);
  if (!flags.has_value() || (flags.value()&0x20u)) return false; // world 1 not supported
  const usize off=(flags.value()&0xc0u)?0xe0u:0x218u;
  const auto linear=mem.read<Vec3>(wrapper+off);
  const auto angular=mem.read<Vec3>(wrapper+off+12);
  const auto zero=[](Vec3 a){return a.x==0 && a.y==0 && a.z==0;};
  return linear.has_value() && angular.has_value() && zero(linear.value()) && zero(angular.value());
}

// This is a selector projection, NOT a full game pair or a live pair
// allocation. The native initializer and special RTTI path may set
// bits 0/1; neither affects the mode-3 ordering or eligibility test.
struct HssOrderedContact {
  u64 body_id=0;
  u32 source_key=0,target_key=0;
  std::optional<u32> source_material{},target_material{};
  f32 fraction=0;
  // Empty scratch slots must be zero-initialized so the large global
  // workspace resides in .bss (Sloperina rejects large .data objects).
  // Set the native flag values only when projecting a real contact.
  u16 pair_flags=0;
  u8 entry_flags=0;
  bool deferred_actor=false;
  f32 separation=0; // native signed gap (negative = penetration), NOT the sort fraction
  bool separation_known=false;
};
inline constexpr usize kHssOrderedContactLimit=128;

inline bool hss_ordered_contact_eligible(const HssOrderedContact& p) noexcept {
  return hss_native_pair_eligible(p.entry_flags,p.pair_flags);
}
inline f32 hss_ordered_contact_priority(const HssOrderedContact& p) noexcept {
  return (p.pair_flags&0x830u)?p.fraction:0.0f;
}
// main+0x37FAC30: only compare fractions when BOTH entries are
// eligible. Ineligible children do not cause a sift; ties choose
// the left child. This is not std::sort or a stable priority sort.
inline bool hss_ordered_less(const HssOrderedContact& a,const HssOrderedContact& b) noexcept {
  return hss_ordered_contact_eligible(a) && hss_ordered_contact_eligible(b) &&
    hss_ordered_contact_priority(a)<hss_ordered_contact_priority(b);
}
inline bool hss_sort_ordered_contacts(std::span<HssOrderedContact> pairs,u32 mode) noexcept {
  if (mode!=0 && mode!=3) return false; // modes 1/2 read live position
  for (const auto& p:pairs)
    if (!(p.fraction>=-1.0e6f && p.fraction<=1.0e6f)) return false;
  if (mode==0) return true;
  const auto sift=[&](usize root,usize count) {
    while (root<count/2) {
      usize child=root*2+1;
      if (child+1<count && hss_ordered_less(pairs[child],pairs[child+1])) ++child;
      if (!hss_ordered_less(pairs[root],pairs[child])) break;
      std::swap(pairs[root],pairs[child]); root=child;
    }
  };
  // The game's heap uses one-based indices; this is the same algorithm
  // with zero-based indices. All-equal complete lists rotate left once.
  for (usize root=pairs.size()/2;root>0;--root) sift(root-1,pairs.size());
  for (usize count=pairs.size();count>1;--count) {
    std::swap(pairs[0],pairs[count-1]); sift(0,count-1);
  }
  return true;
}

// Conversion of the fields relevant to the iterator. Each material
// lookup must return its own record or nullopt; missing words are not
// clank, even if a native full pair would contain zeroed fallback bytes.
using HssMaterialLookup=uptr(*)(uptr,const u32*) noexcept;
inline std::optional<u32> hss_read_contact_material(platform::IMemory& mem,
    HssMaterialLookup lookup,const HssNativeShapeRef& ref,u32 key) noexcept {
  if (!lookup || !ref.material_verified || !ref.wrapper || !ref.shape) return std::nullopt;
  const uptr native=lookup(ref.wrapper,&key);
  if (!native) return std::nullopt;
  const auto word=mem.read<u32>(native+0xc);
  return word.has_value()?std::optional<u32>{word.value()}:std::nullopt;
}
inline std::optional<HssOrderedContact> hss_project_ordered_contact(
    const HssHitBytes& raw,u64 body_id,bool first,bool deferred,
    std::optional<u32> source_word,std::optional<u32> target_word) noexcept {
  HssOrderedContact p{};
  p.pair_flags=0x800;
  p.entry_flags=1; // native append at 0x39CB66C / 0x39CB86C
  p.body_id=body_id;
  p.source_key=load_le<u32>(raw.data()+0x40);
  p.target_key=load_le<u32>(raw.data()+0x68);
  p.source_material=source_word; p.target_material=target_word;
  p.deferred_actor=deferred;
  // x7 (overlap) writes 0 at pair+0x50; x6 writes raw distance /
  // query normalization, which is 1.0 for the verified stationary path.
  const f64 gap=load_le<f64>(raw.data()+0x28);
  // The first-list fraction is zero even when the raw overlap has depth.
  // Only a verified first-list signed gap contributes to confidence.
  p.separation_known=first && gap>=-1.0e6 && gap<=1.0e6;
  if (p.separation_known) p.separation=f32(gap);
  const f64 f=first?0.0:gap;
  if (!(f>=-1.0e6 && f<=1.0e6)) return std::nullopt;
  p.fraction=f32(f);
  return p;
}

enum class HssPipelineStatus : u8 {
  Incompatible, BodyQueryFailed, TargetRejected, NarrowFailed,
  PairLimit, InvalidPair, Complete, StackUnavailable, BindingFailed
};
enum class HssPipelineGate : u8 {
  None, StackRegion, StackBudget, Request, Source, Route, BodyApi,
  Radius, NarrowApi, MaterialApi, TargetAccessor, Target, Narrow,
  PairCapacity, Projection, IdentityChanged
};
enum class HssTargetDetail : u8 {
  None, Motion, World, Accessor, Shape, Metadata, Identity,
  Actor, Inputs, Narrow, Complete
};
struct HssTargetTrace {
  u64 id=0;
  HssTargetDetail detail=HssTargetDetail::None;
  u32 shape_vt=0, flags=0, first=0, second=0, first_key=0;
};
struct HssOrderedPipelineResult {
  HssPipelineStatus status=HssPipelineStatus::Incompatible;
  HssBodyQueryStatus body_status=HssBodyQueryStatus::Incompatible;
  HssNarrowStatus narrow_status=HssNarrowStatus::Incompatible;
  usize bodies=0,pairs=0;
  HssPipelineGate gate=HssPipelineGate::None;
  u32 sort_mode=~0u;
  usize array_capacity=0,stack_headroom=0;
  u64 rejected_body=0;
  usize rejected_count=0, trace_count=0;
  std::array<HssTargetTrace,8> traces{};

  std::optional<HssOrderedContact> selected{};
  // All eligible pairs, not merely the ordered winner. Keep their material
  // and penetration information strictly separate from native selection.
  f32 hookable_depth=0,clank_depth=0;
  bool has_hookable=false,has_clank=false,unresolved_pair=false;
  void observe(const HssOrderedContact& p) noexcept {
    if (!hss_ordered_contact_eligible(p)) return;
    const auto material=(p.entry_flags&1u)?p.target_material:p.source_material;
    if (!material || p.deferred_actor) {unresolved_pair=true; return;}
    const bool hookable=hss_native_material_hookable(*material);
    if (hookable) has_hookable=true;
    else has_clank=true;
    if (!p.separation_known) {unresolved_pair=true; return;}
    auto& depth=hookable?hookable_depth:clank_depth;
    depth=std::max(depth,-p.separation);
  }
  HssAimContact material_outcome() const noexcept {
    if (status!=HssPipelineStatus::Complete) return HssAimContact::Unknown;
    if (!selected) return HssAimContact::Miss;
    const auto material=(selected->entry_flags&1u)?selected->target_material:selected->source_material;
    if (!material || selected->deferred_actor) return HssAimContact::Unknown;
    return hss_native_material_hookable(*material)?HssAimContact::Hookable:HssAimContact::Clank;
  }
};

// An estimate may use the native ordered winner only for a complete
// pipeline result. Misses additionally require the nearby-surface guard.
// Never fall back to the legacy unordered result on a refused ordered call.
inline HssAimContact hss_ordered_aim_outcome(
    const std::optional<HssOrderedPipelineResult>& result,HssMissGuard guard,
    f32 uncertainty=0) noexcept {
  if (!result) return HssAimContact::Unknown;
  const auto nominal=hss_guard_miss(result->material_outcome(),guard,false);
  if (!(uncertainty>0) || (nominal!=HssAimContact::Hookable && nominal!=HssAimContact::Clank))
    return nominal;
  const bool hookable=nominal==HssAimContact::Hookable;
  const f32 depth=hookable?result->hookable_depth:result->clank_depth;
  if (result->unresolved_pair || (result->has_hookable && result->has_clank) ||
      depth<=uncertainty)
    return hookable?HssAimContact::NearHookable:HssAimContact::NearClank;
  return nominal;
}
inline constexpr f32 kHssOrderedAimMissGuardRadius=0.06f;
inline constexpr u32 kHssOrderedAimInterval=hss_aim_interval(HssAimCadence::Steady);
inline constexpr f32 kHssOrderedAimMaxDrift=0.01f;

struct HssOrderedWorkspace {
  HssNarrowWorkspace narrow{};
  std::array<HssOrderedContact,kHssOrderedContactLimit> pairs{};
  HssOrderedWorkspace()=default;
  HssOrderedWorkspace(const HssOrderedWorkspace&)=delete;
  HssOrderedWorkspace& operator=(const HssOrderedWorkspace&)=delete;
};

// Conservative check on the observed writable stack mapping. It only
// bounds remaining mapped bytes, not native code's maximum stack depth.
inline constexpr usize kHssStackReserve=64*1024;
inline std::optional<usize> hss_shadow_stack_headroom(
    const platform::Region& region,uptr marker) noexcept {
  // Horizon type 0xb denotes stack memory. Don't treat a large heap
  // mapping as proof of available stack.
  if (region.type!=0xbu || !region.perm.has(platform::MemPerm::ReadWrite) ||
      !region.base || !region.size ||
      region.base>std::numeric_limits<uptr>::max()-region.size ||
      marker<region.base || marker>=region.end()) return std::nullopt;
  return marker-region.base;
}

struct HssPipelineTarget {
  HssNarrowTarget native{};
  HssNativeShapeRef material_shape{};
  bool deferred_actor=false;
};

// Compose the entire private data flow. Target and material callbacks
// borrow native memory only during this call; the result contains IDs
// and copied words, never a body/shape pointer. An incomplete target set
// never yields a selected contact; independent valid targets are still
// queried for diagnostics. Fatal native failures stop immediately.
template<class TargetReader,class MaterialReader>
HssOrderedPipelineResult hss_run_ordered_pipeline(
    platform::IMemory& mem,const HssOrderedBodyApi& bodies,const HssNarrowApi& narrow,
    const HssFilterBinding& binding,const std::array<u8,0x38>& live,
    const HssOverlapRequest& req,const HssNativeShapeRef& source,
    f32 minimum,u32 sort_mode,usize pair_capacity,
    HssOrderedWorkspace& scratch,TargetReader&& read_target,MaterialReader&& material) noexcept {
  HssOrderedPipelineResult out{};
  out.sort_mode=sort_mode; out.array_capacity=pair_capacity;
  if (!source.wrapper || !source.shape || (sort_mode!=0 && sort_mode!=3) ||
      !pair_capacity) {out.gate=HssPipelineGate::Route; return out;}
  const auto query=hss_make_stationary_body_query(binding,live,binding.bullet,binding.set,req,minimum);
  if (!query) {out.gate=HssPipelineGate::Request; return out;}
  const auto ordered=hss_run_ordered_body_query(mem,bodies,*query);
  out.body_status=ordered.status;
  out.bodies=ordered.count;
  if (ordered.status!=HssBodyQueryStatus::Complete) {
    out.status=HssPipelineStatus::BodyQueryFailed; out.gate=HssPipelineGate::BodyApi; return out;
  }
  // Copied raw records can contain borrowed native pointer values.
  // Scrub both fixed-size lists even on early exits from the visitor.
  struct ClearCopied {
    HssNarrowWorkspace& w;
    ~ClearCopied() {
      w.result.first.records.fill(HssHitBytes{});
      w.result.second.records.fill(HssHitBytes{});
      w.result.reset();
    }
  } clear{scratch.narrow};
  auto& pairs=scratch.pairs;
  const auto visit=hss_visit_ordered_bodies(mem,bodies,ordered,[&](u64 id,uptr body,uptr wrapper) noexcept {
    HssTargetTrace ignored{};
    auto& trace=out.trace_count<out.traces.size()?out.traces[out.trace_count++]:ignored;
    trace.id=id;
    const auto reject=[&]() {
      if (!out.rejected_count++) out.rejected_body=id;
      out.status=HssPipelineStatus::TargetRejected; out.gate=HssPipelineGate::Target;
      return true; // safe preflight refusal, not a native query failure
    };
    const auto t=read_target(id,body,wrapper,trace);
    if (!t) return reject();
    if (t->native.body_id!=id || t->native.body!=body ||
        t->native.wrapper!=wrapper || t->native.world!=bodies.world ||
        t->native.source_shape!=source.shape || t->native.target_shape!=t->material_shape.shape) {
      trace.detail=HssTargetDetail::Identity; return reject();
    }
    auto inputs=hss_make_stationary_narrow_inputs(binding,live,binding.bullet,binding.set,req,t->native);
    if (!inputs) {trace.detail=HssTargetDetail::Inputs; return reject();}
    trace.detail=HssTargetDetail::Narrow;
    const auto& n=hss_run_stationary_narrow_into(mem,narrow,*inputs,t->native,scratch.narrow);
    out.narrow_status=n.status;
    if (n.status!=HssNarrowStatus::Complete) {
      out.rejected_body=id;
      out.status=HssPipelineStatus::NarrowFailed; out.gate=HssPipelineGate::Narrow; return false;
    }
    trace.first=u32(n.first.count); trace.second=u32(n.second.count);
    if (trace.first) trace.first_key=load_le<u32>(n.first.hits()[0].data()+0x68);
    else if (trace.second) trace.first_key=load_le<u32>(n.second.hits()[0].data()+0x68);
    trace.detail=HssTargetDetail::Complete;
    // Preserve target order, duplicates and x7-before-x6 exactly.
    for (const auto* list:{&n.first,&n.second}) {
      for (const auto& raw:list->hits()) {
        if (out.pairs>=pairs.size() || out.pairs>=pair_capacity) {
          out.rejected_body=id; out.status=HssPipelineStatus::PairLimit; out.gate=HssPipelineGate::PairCapacity; return false;
        }
        const auto s=material(source,load_le<u32>(raw.data()+0x40));
        const auto d=material(t->material_shape,load_le<u32>(raw.data()+0x68));
        const auto p=hss_project_ordered_contact(raw,id,list==&n.first,t->deferred_actor,s,d);
        if (!p) {out.rejected_body=id; out.status=HssPipelineStatus::InvalidPair; out.gate=HssPipelineGate::Projection; return false;}
        pairs[out.pairs++]=*p;
      }
    }
    return true;
  });
  if (visit!=HssBodyVisitStatus::Complete) {
    if (out.status==HssPipelineStatus::Incompatible) {out.status=HssPipelineStatus::TargetRejected; out.gate=HssPipelineGate::Target;}
    return out;
  }
  if (out.rejected_count) return out; // no selected contact from an incomplete list
  auto sorted=std::span<HssOrderedContact>{pairs.data(),out.pairs};
  if (!hss_sort_ordered_contacts(sorted,sort_mode)) {
    out.status=HssPipelineStatus::InvalidPair; out.gate=HssPipelineGate::Projection; return out;
  }
  for (const auto& p:sorted) if (hss_ordered_contact_eligible(p)) {
    if (!out.selected) out.selected=p;
    out.observe(p);
  }
  out.status=HssPipelineStatus::Complete; out.rejected_body=0;
  return out;
}

// Native route adapter, only armed by explicit shadow opt-in. Source geometry is
// verified by the caller against the live capsule and request. Do not
// run for unknown/moving targets or enemy-specific actor logic.
using HssTargetShapeAccessor=uptr(*)(uptr) noexcept;
inline std::optional<HssPipelineTarget> hss_read_ordered_target(
    platform::IMemory& mem,uptr base,const HssOrderedBodyApi& bodies,
    const HssNativeShapeRef& source,u64 id,uptr body,uptr wrapper,
    HssTargetShapeAccessor get_shape,HssTargetTrace& trace) noexcept {
  trace.detail=HssTargetDetail::Motion;
  const auto flags=mem.read<u64>(wrapper+0x70);
  if (flags.has_value()) trace.flags=u32(flags.value());
  if (!hss_native_stationary_target(mem,wrapper)) return std::nullopt;
  trace.detail=HssTargetDetail::World;
  // Confirm the same world index resolved by 0x39CA680.
  const auto world_holder=mem.read_ptr(base+0x4c18258);
  if (!world_holder.has_value() || !world_holder.value()) return std::nullopt;
  const auto manager=mem.read_ptr(world_holder.value());
  if (!manager.has_value() || !manager.value()) return std::nullopt;
  const auto config=mem.read_ptr(manager.value()+0xc0);
  if (!config.has_value() || !config.value()) return std::nullopt;
  const auto physics=mem.read_ptr(config.value()+0xc8);
  if (!physics.has_value() || !physics.value()) return std::nullopt;
  const auto world=mem.read_ptr(physics.value()+0xe0);
  if (!world.has_value() || world.value()!=bodies.world) return std::nullopt;
  trace.detail=HssTargetDetail::Accessor;
  // Mirror the target wrapper's native mutex-protected load (0xA36E10).
  // The world lock is already held; do not retain the borrowed shape.
  if (!get_shape || !mem.is_mapped(wrapper+0x38,8,platform::MemPerm::ReadWrite))
    return std::nullopt;
  const uptr shape_wrapper=get_shape(wrapper);
  trace.detail=HssTargetDetail::Shape;
  if (shape_wrapper) {
    const auto vt=mem.read_ptr(shape_wrapper);
    if (vt.has_value() && vt.value()>=base && vt.value()-base<=0xffffffffull)
      trace.shape_vt=u32(vt.value()-base);
  }
  const auto ref=hss_read_native_shape(mem,base,shape_wrapper);
  if (!ref) return std::nullopt;
  trace.detail=HssTargetDetail::Metadata;
  const auto target=hss_read_narrow_target(mem,bodies.world,body,wrapper,source.shape,ref->shape);
  if (!target) return std::nullopt;
  trace.detail=HssTargetDetail::Identity;
  if (target->body_id!=id) return std::nullopt;
  trace.detail=HssTargetDetail::Actor;
  const auto holder=mem.read_ptr(wrapper+0x108);
  if (!holder.has_value()) return std::nullopt;
  bool actor=false;
  if (holder.value()) {
    const auto ptr=mem.read_ptr(holder.value()+8);
    if (!ptr.has_value()) return std::nullopt;
    actor=ptr.value()!=0;
  }
  return HssPipelineTarget{*target,*ref,actor};
}

// Complete native binding entry, called only by the opt-in shadow.
// It is only valid for the verified
// 1.0.0 executable, synchronized world 0 query thread, an immutable
// proposed point, and a freshly captured native filter binding. World
// locking remains the responsibility of the caller.
inline HssOrderedPipelineResult hss_run_bound_ordered_pipeline(
    platform::IMemory& mem,uptr base,uptr world,const HssFilterBinding& binding,
    const std::array<u8,0x38>& live,const HssOverlapRequest& req,
    HssOrderedWorkspace& scratch,bool allow_estimate=false) noexcept {
  HssOrderedPipelineResult out{};
  const auto reject=[&](HssPipelineGate gate) {
    out.status=HssPipelineStatus::BindingFailed; out.gate=gate; return out;
  };
  if (!base || !world || (!req.actual && !allow_estimate)) return reject(HssPipelineGate::Request);
  const auto source=hss_read_ordered_source(mem,base,binding.bullet,req);
  if (!source) return reject(HssPipelineGate::Source);
  const auto route=hss_read_ordered_route(mem,binding.bullet,binding.set);
  if (!route) return reject(HssPipelineGate::Route);
  out.sort_mode=route->sort_mode; out.array_capacity=route->capacity;
  // 0xC435DC..E8 selects mode 3 immediately after constructing this
  // bullet object's contact set. Unexpected runtime mode stays unknown.
  if (route->sort_mode!=3) return reject(HssPipelineGate::Route);
  const auto bodies=hss_bind_ordered_body_api(mem,base,world);
  if (!bodies) return reject(HssPipelineGate::BodyApi);
  const auto minimum=hss_read_capsule_minimum(mem,base);
  if (!minimum) return reject(HssPipelineGate::Radius);
  const auto narrow=hss_bind_narrow_api(mem,base,*bodies);
  if (!narrow) return reject(HssPipelineGate::NarrowApi);
  const auto material_first=mem.read<u32>(base+0x484540);
  const auto material_second=mem.read<u32>(base+0x484544);
  if (!material_first.has_value() || material_first.value()!=0xb4001c20u ||
      !material_second.has_value() || material_second.value()!=0xd503237fu)
    return reject(HssPipelineGate::MaterialApi);
  const auto getter_first=mem.read<u32>(base+0xa36e10);
  const auto getter_load=mem.read<u32>(base+0xa36e2c);
  if (!getter_first.has_value() || getter_first.value()!=0xd503237fu ||
      !getter_load.has_value() || getter_load.value()!=0xf9401674u)
    return reject(HssPipelineGate::TargetAccessor);
  const auto get=reinterpret_cast<HssMaterialLookup>(base+0x484540);
  const auto get_shape=reinterpret_cast<HssTargetShapeAccessor>(base+0xa36e10);
  out=hss_run_ordered_pipeline(mem,*bodies,*narrow,binding,live,req,*source,
      *minimum,route->sort_mode,route->capacity,scratch,
      [&](u64 id,uptr body,uptr wrapper,HssTargetTrace& trace) noexcept {
        return hss_read_ordered_target(mem,base,*bodies,*source,id,body,wrapper,get_shape,trace);
      },
      [&](const HssNativeShapeRef& ref,u32 key) noexcept {
        return hss_read_contact_material(mem,get,ref,key);
      });
  // Revalidate source shape and live set identity before publishing any
  // result. This is a check, not a replacement for the native world lock.
  if (out.status!=HssPipelineStatus::Complete) return out;
  const auto after=hss_read_ordered_source(mem,base,binding.bullet,req);
  const auto end_route=hss_read_ordered_route(mem,binding.bullet,binding.set);
  if (!after || !end_route || after->shape!=source->shape || after->wrapper!=source->wrapper ||
      after->handle!=source->handle || end_route->sort_mode!=route->sort_mode ||
      end_route->capacity!=route->capacity) {
    out.selected.reset();
    return reject(HssPipelineGate::IdentityChanged);
  }
  return out;
}

} // namespace gz::game
