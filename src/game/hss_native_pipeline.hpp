#pragma once

#include "game/env.hpp"
#include "game/offsets.hpp"
#include "game/hss_native_narrow.hpp"
#include "game/hss_native_material.hpp"

namespace gz::game {

// Borrowed pointers: only valid in the locked query frame. Resolve the
// known one-load virtual getters without invoking arbitrary virtual code.
struct HssNativeShapeRef {
  uptr wrapper=0, handle=0, shape=0;
  bool material_verified=false;
  // Type-8 wrapper with the raw shape observed on Water Temple targets.
  // Eligibility is additionally checked against the native contact key.
  bool mesh_candidate=false;
  uptr game_base=0;
};
inline std::optional<HssNativeShapeRef> hss_read_native_shape(
    platform::IMemory& mem,uptr base,uptr wrapper) noexcept {
  if (!base || !wrapper) return std::nullopt;
  const auto read=[&](uptr p) {
    const auto v=mem.read_ptr(p); return v.has_value()?v.value():uptr{0};
  };
  const uptr vt=read(wrapper);
  // Geometry getter families verified against the hash-matched NSO's
  // concrete vtables. The original three material decoders stay enabled. The type-8
  // family has a separately guarded, key-dependent material path.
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
    const bool mesh=f.vt==0x4bcc1e0 && read(raw)==base+0x482eee8 &&
        game::read_or<u32>(&mem,base+f.type,0u)==0x52800100u &&
        game::read_or<u32>(&mem,base+f.type+4,0u)==0xd65f03c0u;
    return HssNativeShapeRef{wrapper,handle,raw,f.material,mesh,base};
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
enum class HssMotionRejection : u8 {
  FlagsUnreadable, Stationary, UnsupportedWorld, LinearUnreadable,
  AngularUnreadable, Moving
};

// Experimental aim-only approximation. The native dispatcher itself
// compares with exact zero; keep its classification intact.
inline constexpr f32 kHssResidualAngularLimit=1.0e-5f;
struct HssTargetMotion {
  u64 flags=0;
  u32 vector_offset=0;
  bool flags_read=false,linear_read=false,angular_read=false;
  Vec3 linear{},angular{};
  HssMotionRejection reason=HssMotionRejection::FlagsUnreadable;
  bool stationary() const noexcept { return reason==HssMotionRejection::Stationary; }
  bool residual_angular() const noexcept {
    if (reason!=HssMotionRejection::Moving || !flags_read || !linear_read ||
        !angular_read || (flags&0x20u) || linear.x!=0 || linear.y!=0 || linear.z!=0)
      return false;
    // Compare the vector magnitude, not each component. Double precision
    // avoids intermediate underflow and rejects NaNs/infinities by comparison.
    const f64 x=angular.x,y=angular.y,z=angular.z,limit=kHssResidualAngularLimit;
    return x*x+y*y+z*z<=limit*limit;
  }
};

inline HssTargetMotion hss_read_target_motion(platform::IMemory& mem,uptr wrapper) noexcept {
  HssTargetMotion out{};
  const auto flags=mem.read<u64>(wrapper+0x70);
  if (!flags.has_value()) return out;
  out.flags_read=true; out.flags=flags.value();
  if (out.flags&0x20u) {out.reason=HssMotionRejection::UnsupportedWorld; return out;}
  out.vector_offset=(out.flags&0xc0u)?0xe0u:0x218u;
  const auto linear=mem.read<Vec3>(wrapper+out.vector_offset);
  const auto angular=mem.read<Vec3>(wrapper+out.vector_offset+12);
  if (linear.has_value()) {out.linear_read=true; out.linear=linear.value();}
  if (angular.has_value()) {out.angular_read=true; out.angular=angular.value();}
  const auto zero=[](Vec3 a){return a.x==0 && a.y==0 && a.z==0;};
  if (!out.linear_read) out.reason=HssMotionRejection::LinearUnreadable;
  else if (!out.angular_read) out.reason=HssMotionRejection::AngularUnreadable;
  else out.reason=zero(out.linear)&&zero(out.angular)?
      HssMotionRejection::Stationary:HssMotionRejection::Moving;
  return out;
}

inline bool hss_native_stationary_target(platform::IMemory& mem,uptr wrapper) noexcept {
  return hss_read_target_motion(mem,wrapper).stationary();
}

// A diagnostic-only copy, collected under the existing world lock.
// No native calls, pointers, or actor/shape mutations are retained.
struct HssRejectedMotionTrace {
  u64 id=0;
  HssTargetMotion motion{};
  bool identity_valid=false, position_read=false, aabb_read=false;
  bool transform_read=false, transform_rigid=false;
  u32 wrapper_vt=0,shape_candidate_vt=0,raw_shape_vt=0;
  // 0 = identity not validated; 1 = absent; 2 = unreadable; 3 = named.
  u8 actor_status=0;
  std::array<char,48> actor_name{};
  Vec3 position{};
  // Exact single-precision words of the row-major native 3x4 pose.
  // Zero-initialize the large event queues (Mat34 defaults to identity).
  std::array<u32,12> transform_words{};
  std::array<u32,6> aabb_words{};
};

inline HssRejectedMotionTrace hss_snapshot_rejected_motion(platform::IMemory& mem,
    uptr base,u64 id,uptr body,uptr wrapper,const HssTargetMotion& motion) noexcept {
  HssRejectedMotionTrace out{};
  out.id=id; out.motion=motion;
  const auto read_ptr=[&](uptr addr)->uptr {
    const auto p=mem.read_ptr(addr); return p.has_value()?p.value():0;
  };
  const auto vt_offset=[&](uptr ptr)->u32 {
    const auto vt=ptr?read_ptr(ptr):0;
    return base && vt>=base && vt-base<=0xffffffffull?u32(vt-base):0;
  };
  const auto body_id=mem.read<u32>(body+0x58);
  const auto identity=read_ptr(wrapper+0x78);
  if (!identity) return out;
  const auto full=mem.read<u64>(identity+8);
  if (!body_id.has_value() || body_id.value()!=u32(id) ||
      read_ptr(body+0xb8)!=wrapper || !full.has_value() || full.value()!=id)
    return out;
  out.identity_valid=true;
  out.wrapper_vt=vt_offset(wrapper);
  const auto matrix=mem.read<Mat34>(wrapper+0x80);
  if (matrix.has_value()) {
    const auto& m=matrix.value();
    out.transform_read=true;
    out.transform_rigid=hss_narrow_rigid(m);
    for (usize row=0;row<3;++row)
      for (usize col=0;col<4;++col)
        out.transform_words[row*4+col]=std::bit_cast<u32>(m.m[row][col]);
    const Vec3 p{m.m[0][3],m.m[1][3],m.m[2][3]};
    if (p.bounded(1000000.0f)) {out.position_read=true;out.position=p;}
  }
  // Documented hknpBody bounds storage; keep exact words even if the
  // encoding is not readable as a plausible world-space float AABB.
  const auto aabb=mem.read<std::array<u32,6>>(body+0x60);
  if (aabb.has_value()) {out.aabb_read=true;out.aabb_words=aabb.value();}
  // Verified accessor main+0xA36E2C loads wrapper+0x28 under a mutex.
  // Here merely sample the raw pointer under the world lock, DO NOT
  // acquire the mutex or call the accessor on a rejected body.
  // Treat this as a candidate, never as usable query geometry.
  const auto shape=read_ptr(wrapper+0x28);
  out.shape_candidate_vt=vt_offset(shape);
  if (shape && out.shape_candidate_vt) {
    if (const auto ref=hss_read_native_shape(mem,base,shape))
      out.raw_shape_vt=vt_offset(ref->shape);
  }
  const auto holder=mem.read_ptr(wrapper+0x108);
  out.actor_status=2;
  if (!holder.has_value()) return out;
  if (!holder.value()) {out.actor_status=1;return out;}
  const auto actor=mem.read_ptr(holder.value()+8);
  if (!actor.has_value()) return out;
  if (!actor.value()) {out.actor_status=1;return out;}
  const auto name=read_guest_cstr<48>(mem,read_ptr(actor.value()+off::kActorName));
  if (!name || name->view().empty()) return out;
  usize n=0;
  for (const char c:name->view()) {
    if (n+1>=out.actor_name.size()) break;
    if (c<32 || c>126) return out;
    out.actor_name[n++]=c;
  }
  out.actor_name[n]=0;
  out.actor_status=3;
  return out;
}

// The native hit builder (0x2FEE818..0x2FEE840) uses the ordinary
// material predicate when the actor has no override component, or its
// component kind is not 1. Kind 1 requires further actor-specific logic.
// This is only evidence for a low-confidence stationary mesh estimate;
// later native tag and hit-response logic is not reproduced here.
enum class HssActorRoute : u8 {
  Unknown, NoComponent, MaterialKind, OverrideKind, SpecialBody,
  HolderUnverified, LifetimeUnverified, BodyMetadataUnreadable,
  ComponentUnverified, KindUnreadable, IdentityChanged
};
struct HssActorMaterialRoute {
  HssActorRoute route=HssActorRoute::Unknown;
  u32 kind_plus_one=0;
  bool material_only() const noexcept {
    return route==HssActorRoute::NoComponent || route==HssActorRoute::MaterialKind;
  }
};
inline HssActorMaterialRoute hss_read_actor_material_route(
    platform::IMemory& mem,uptr base,uptr wrapper,uptr holder,uptr actor) noexcept {
  if (!base || !wrapper || !holder || !actor) return {};
  // Only the verified actor-holder cast returns the same object for the
  // native RTTI token (0xB199B0..0xB199C8). Never invoke a virtual function.
  const auto hvt=mem.read_ptr(holder);
  if (!hvt.has_value() || (hvt.value()!=base+0x4b0cd10 && hvt.value()!=base+0x4b3b980) ||
      game::read_or<uptr>(&mem,hvt.value(),0)!=base+0xb19990 ||
      game::read_or<uptr>(&mem,hvt.value()+8,0)!=base+0x30108c0 ||
      game::read_or<u32>(&mem,base+0xb199b8,0)!=0xeb09003fu ||
      game::read_or<u32>(&mem,base+0x2fee818,0)!=0xf9413908u ||
      game::read_or<u32>(&mem,base+0x2fee83c,0)!=0x7100041fu)
    return {HssActorRoute::HolderUnverified,0};
  const auto state=mem.read<u32>(actor+0x2c);
  const auto refs=mem.read<i32>(actor+0x1b8);
  if (!state.has_value() || state.value()<2 || state.value()>6 ||
      !refs.has_value() || refs.value()<0) return {HssActorRoute::LifetimeUnverified,0};
  // The post-material builder treats body kind 4 specially; leave that
  // path to the actual game rather than treating its contact as a clank.
  const auto metadata=mem.read_ptr(wrapper+0x150);
  if (!metadata.has_value() || !metadata.value()) return {HssActorRoute::BodyMetadataUnreadable,0};
  const auto body_kind=mem.read<u32>(metadata.value()+8);
  if (!body_kind.has_value()) return {HssActorRoute::BodyMetadataUnreadable,0};
  if ((body_kind.value()&0x3fu)==4) return {HssActorRoute::SpecialBody,0};
  const auto components=mem.read_ptr(actor+off::kActorComponents);
  if (!components.has_value()) return {HssActorRoute::ComponentUnverified,0};
  HssActorMaterialRoute out{};
  uptr component=0;
  if (!components.value()) out.route=HssActorRoute::NoComponent;
  else {
    const auto ptr=mem.read_ptr(components.value()+0x130);
    if (!ptr.has_value()) return {HssActorRoute::ComponentUnverified,0};
    component=ptr.value();
    if (!component) out.route=HssActorRoute::NoComponent;
    else {
      // The native kind getter uses +0x28 only if the virtual cast
      // slot equals main+0x919B30 (0x50F7F8..0x50F818).
      const auto vt=mem.read_ptr(component);
      if (!vt.has_value() || vt.value()!=base+0x4ae2188 ||
          game::read_or<uptr>(&mem,vt.value(),0)!=base+0x919b30 ||
          game::read_or<uptr>(&mem,base+0x4c20df0,0)!=base+0x919b30 ||
          game::read_or<u32>(&mem,base+0x50f818,0)!=0xb9402800u)
        return {HssActorRoute::ComponentUnverified,0};
      const auto kind=mem.read<u32>(component+0x28);
      if (!kind.has_value() || kind.value()>6) return {HssActorRoute::KindUnreadable,0};
      out.kind_plus_one=kind.value()+1;
      out.route=kind.value()==1?HssActorRoute::OverrideKind:HssActorRoute::MaterialKind;
    }
  }
  // Physics lock protects the query; actor lifetimes are not inferred
  // from that lock. Recheck borrowed identities before using the evidence.
  if (game::read_or<uptr>(&mem,wrapper+0x108,0)!=holder ||
      game::read_or<uptr>(&mem,holder+8,0)!=actor ||
      game::read_or<uptr>(&mem,actor+off::kActorComponents,~uptr{0})!=components.value() ||
      (components.value() && game::read_or<uptr>(&mem,components.value()+0x130,~uptr{0})!=component))
    return {HssActorRoute::IdentityChanged,0};
  return out;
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
  bool residual_mesh=false;
  HssActorMaterialRoute actor_route{};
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
// Type-8 wrapper / raw type-7 shape observed on the Water Temple target.
// The game resolves keys through the nested shape's registered decoder
// (main+0x484938..0x484A34), then selects a 16-byte material record.
// These are borrowed, read-only views: the native lookup supplies the
// material index; never derive an index from an assumed shape-key layout.
enum class HssMeshMaterialGate : u8 {
  NotAttempted, Shape, Key, Metadata, Table, InnerShape, Dispatcher, ReturnedRecord, Complete
};
struct HssMeshMaterialTrace {
  HssMeshMaterialGate gate=HssMeshMaterialGate::NotAttempted;
  u8 inner_type_plus_one=0;
  u32 table_count=0;
};
struct HssMeshMaterialTable {
  uptr records=0;
  u32 count=0;
  bool contains(uptr address) const noexcept {
    if (address<records) return false;
    const uptr delta=address-records;
    return !(delta&0xfu) && delta/16u<count && delta/16u<=0x1fffu;
  }
};
inline std::optional<HssMeshMaterialTable> hss_read_mesh_material_table(
    platform::IMemory& mem,const HssNativeShapeRef& ref,u32 key,
    HssMeshMaterialTrace& trace) noexcept {
  trace.gate=HssMeshMaterialGate::Shape;
  const auto kind=mem.read<u8>(ref.shape+0x18);
  if (!ref.mesh_candidate || !ref.game_base || !ref.shape ||
      !kind.has_value() || kind.value()!=7) return std::nullopt;
  trace.gate=HssMeshMaterialGate::Key;
  if (key==~0u) return std::nullopt; // native invalid key / fallback
  trace.gate=HssMeshMaterialGate::Metadata;
  const uptr meta=game::read_ptr(&mem,ref.shape+0x30);
  if (!meta) return std::nullopt;
  trace.gate=HssMeshMaterialGate::Table;
  const auto count=mem.read<i32>(meta+0x18);
  const uptr records=game::read_ptr(&mem,meta+0x20);
  if (!count.has_value() || count.value()<=0 ||
      !records || (records&3u) || !mem.is_mapped(records,16,platform::MemPerm::Read))
    return std::nullopt;
  trace.table_count=u32(count.value());
  trace.gate=HssMeshMaterialGate::InnerShape;
  const uptr inner=game::read_ptr(&mem,meta+0x28);
  if (!inner || !game::read_ptr(&mem,inner)) return std::nullopt;
  const auto inner_type=mem.read<u8>(inner+0x18);
  if (!inner_type.has_value()) return std::nullopt;
  if (inner_type.value()<255u) trace.inner_type_plus_one=u8(inner_type.value()+1);
  if (inner_type.value()>0x12u) return std::nullopt;
  trace.gate=HssMeshMaterialGate::Dispatcher;
  // The GOT points at the live global dispatcher pointer. Refuse an
  // unexpected global or unregistered/non-game decoder before the call.
  const uptr base=ref.game_base;
  const uptr global=game::read_ptr(&mem,base+0x4c21bd8);
  if (global!=base+0x4d05260) return std::nullopt;
  const uptr dispatch=game::read_ptr(&mem,global);
  if (!dispatch || dispatch>~uptr{0}-0x24f8u) return std::nullopt;
  const uptr fn=game::read_ptr(&mem,dispatch+usize(inner_type.value())*0x200u+0xf8u);
  if (fn<base || fn-base>=0x3be6850u || (fn&3u) ||
      !mem.is_mapped(fn,4,platform::MemPerm::Exec)) return std::nullopt;
  return HssMeshMaterialTable{records,u32(count.value())};
}
inline std::optional<std::array<u32,4>> hss_read_material_record(platform::IMemory& mem,
    HssMaterialLookup lookup,const HssNativeShapeRef& ref,u32 key,
    HssMeshMaterialTrace* mesh_trace=nullptr) noexcept {
  if (!lookup || !ref.wrapper || !ref.shape) return std::nullopt;
  // Keep the three original material families unchanged.
  HssMeshMaterialTrace local{};
  auto& trace=mesh_trace?*mesh_trace:local;
  std::optional<HssMeshMaterialTable> table{};
  if (!ref.material_verified) {
    if (!ref.mesh_candidate) return std::nullopt;
    table=hss_read_mesh_material_table(mem,ref,key,trace);
    if (!table) return std::nullopt;
    trace.gate=HssMeshMaterialGate::ReturnedRecord;
  }
  const uptr native=lookup(ref.wrapper,&key);
  // Reject the wrapper's default material or any other fallback address.
  if (!native || (table && !table->contains(native))) return std::nullopt;
  const auto words=mem.read<std::array<u32,4>>(native);
  if (!words.has_value()) return std::nullopt;
  if (table) trace.gate=HssMeshMaterialGate::Complete;
  return words.value();
}
inline std::optional<u32> hss_read_contact_material(platform::IMemory& mem,
    HssMaterialLookup lookup,const HssNativeShapeRef& ref,u32 key) noexcept {
  const auto words=hss_read_material_record(mem,lookup,ref,key);
  return words?std::optional<u32>{(*words)[3]}:std::nullopt;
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
  Actor, Inputs, Narrow, Complete, WaterVolume
};
struct HssTargetTrace {
  u64 id=0;
  HssTargetDetail detail=HssTargetDetail::None;
  u32 shape_vt=0, flags=0, first=0, second=0, first_key=0;
  bool angular_tolerance_used=false;
  HssWaterVolume water_check=HssWaterVolume::NotCandidate;
  Vec3 tolerated_angular{};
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
  u32 water_volumes=0;
  std::array<HssTargetTrace,8> traces{};
  // Bound diagnostic snapshots separately from ordinary per-target traces,
  // so the rejected body is recorded even when it is beyond the first 8.
  u32 motion_rejected=0,motion_copied=0;
  std::array<HssRejectedMotionTrace,2> motion_traces{};
  u32 angular_tolerated=0;
  u64 first_tolerated_body=0;
  Vec3 first_tolerated_angular{};
  // Refuse direct contacts on the approximated motion route unless the
  // separately corroborated, low-confidence mesh exception applies.
  bool approximate_contact=false;
  // These are copied evidence, not independently verified native outcomes.
  bool stationary_clank_candidate=false,agreed_stationary_clank=false;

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
    if (approximate_contact && stationary_clank_candidate && selected && agreed_stationary_clank)
      return HssAimContact::NearClank;
    if (approximate_contact) return HssAimContact::Unknown;
    if (!selected) return HssAimContact::Miss;
    const auto material=(selected->entry_flags&1u)?selected->target_material:selected->source_material;
    if (!material || selected->deferred_actor) return HssAimContact::Unknown;
    return hss_native_material_hookable(*material)?HssAimContact::Hookable:HssAimContact::Clank;
  }
};

// Every eligible ordered pair must support the same low-confidence
// clank estimate. Mixed materials, other bodies, unresolved materials
// and any actor override retain the normal unknown result.
inline bool hss_stationary_clank_pair(const HssOrderedContact& p,
                                      const HssOrderedContact& winner) noexcept {
  return p.residual_mesh && p.actor_route.material_only() && (p.entry_flags&1u) &&
      p.body_id==winner.body_id && p.target_material && winner.target_material &&
      *p.target_material==*winner.target_material &&
      !hss_native_material_hookable(*p.target_material);
}

// The independent all-hit overlap must corroborate the selected native
// body AND key. Do not substitute another key's material, an empty
// result, truncated records or a mixed body/material result.
inline bool hss_confirm_stationary_clank(const HssOrderedPipelineResult& r,
    std::span<const HssHitBytes> raw,std::span<const HssMaterialHit> materials,
    bool truncated,bool exact_point) noexcept {
  if (exact_point || truncated || raw.size()!=materials.size() ||
      r.status!=HssPipelineStatus::Complete || !r.approximate_contact ||
      !r.stationary_clank_candidate || !r.selected) return false;
  const auto& p=*r.selected;
  if (!hss_stationary_clank_pair(p,p)) return false;
  bool match=false;
  for (usize i=0;i<materials.size();++i) {
    const auto& m=materials[i];
    if (m.kind==HssHitKind::Self) continue;
    if (m.kind!=HssHitKind::Other || !m.flags || m.body!=u32(p.body_id) ||
        *m.flags!=*p.target_material || hss_native_material_hookable(*m.flags)) return false;
    match|=load_le<u32>(raw[i].data()+0x68)==p.target_key;
  }
  return match;
}

// An estimate may use the native ordered winner only for a complete
// pipeline result. Misses additionally require the nearby-surface guard.
// Never substitute an unordered result when contact ordering cannot be verified.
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
inline std::optional<usize> hss_query_stack_headroom(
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
  HssActorMaterialRoute actor_route{};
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
    if (trace.angular_tolerance_used && !out.angular_tolerated++) {
      out.first_tolerated_body=id;
      out.first_tolerated_angular=trace.tolerated_angular;
    }
    if (!t && trace.detail==HssTargetDetail::WaterVolume &&
        trace.water_check==HssWaterVolume::Verified) {
      ++out.water_volumes;
      return true;
    }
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
    if (trace.angular_tolerance_used && (trace.first || trace.second))
      out.approximate_contact=true;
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
        auto p=hss_project_ordered_contact(raw,id,list==&n.first,t->deferred_actor,s,d);
        if (!p) {out.rejected_body=id; out.status=HssPipelineStatus::InvalidPair; out.gate=HssPipelineGate::Projection; return false;}
        p->residual_mesh=trace.angular_tolerance_used && t->material_shape.mesh_candidate;
        p->actor_route=t->actor_route;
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
    if (!out.selected) {
      out.selected=p;
      out.stationary_clank_candidate=true;
    }
    out.stationary_clank_candidate &= hss_stationary_clank_pair(p,*out.selected);
    out.observe(p);
  }
  out.status=HssPipelineStatus::Complete; out.rejected_body=0;
  return out;
}

// Native route adapter, used by the native HSS predictor. Source geometry is
// verified by the caller against the live capsule and request. Do not
// run for unknown or significantly moving targets, or reproduce actor-specific logic.
using HssTargetShapeAccessor=uptr(*)(uptr) noexcept;
inline std::optional<HssPipelineTarget> hss_read_ordered_target(
    platform::IMemory& mem,uptr base,const HssOrderedBodyApi& bodies,
    const HssNativeShapeRef& source,u64 id,uptr body,uptr wrapper,
    HssTargetShapeAccessor get_shape,HssTargetTrace& trace,
    HssTargetMotion* motion_rejection=nullptr,bool allow_residual_angular=false) noexcept {
  trace.detail=HssTargetDetail::Motion;
  const auto motion=hss_read_target_motion(mem,wrapper);
  if (motion.flags_read) trace.flags=u32(motion.flags);
  if (!motion.stationary()) {
    if (!allow_residual_angular || !motion.residual_angular()) {
      if (motion_rejection) *motion_rejection=motion;
      return std::nullopt;
    }
    trace.angular_tolerance_used=true;
    trace.tolerated_angular=motion.angular;
  }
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
  // The game's broadphase includes water volumes even deep underwater.
  // Never run a solid-shape narrow query on a verified water volume.
  // Identity is checked independently of the possibly unsupported raw shape.
  if (trace.shape_vt==kHssWaterShapeVt) {
    trace.water_check=hss_read_water_volume(mem,base,wrapper,shape_wrapper);
    if (trace.water_check==HssWaterVolume::Verified) {
      const auto identity=mem.read_ptr(wrapper+0x78);
      if (motion.stationary() && identity.has_value() && identity.value() &&
          mem.read<u64>(identity.value()+8).value_or(0)==id &&
          mem.read<u32>(body+0x58).value_or(~0u)==u32(id) &&
          mem.read_ptr(body+0xb8).value_or(0)==wrapper) {
        trace.detail=HssTargetDetail::WaterVolume;
        return std::nullopt;
      }
      trace.water_check=HssWaterVolume::Unverified;
    }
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
  HssActorMaterialRoute actor_route{};
  if (holder.value()) {
    const auto ptr=mem.read_ptr(holder.value()+8);
    if (!ptr.has_value()) return std::nullopt;
    actor=ptr.value()!=0;
    if (actor && trace.angular_tolerance_used && ref->mesh_candidate)
      actor_route=hss_read_actor_material_route(mem,base,wrapper,holder.value(),ptr.value());
  }
  return HssPipelineTarget{*target,*ref,actor,actor_route};
}

// Flag any independent overlap with a tolerated body (or truncated
// overlap). Normally a veto; only the separately corroborated mesh
// clank exception can relax it. No unordered miss fallback.
inline bool hss_residual_overlap_conflict(const HssOverlapResult& overlap,u64 id) noexcept {
  if (overlap.status!=HssOverlapResult::Status::Complete || overlap.truncated ||
      overlap.count<0 || usize(overlap.count)>overlap.all.size()) return true;
  for (i32 i=0;i<overlap.count;++i)
    if (load_le<u32>(overlap.all[usize(i)].data()+0x58)==u32(id)) return true;
  return false;
}

// Complete native binding entry, shared by the predictor and exact-point diagnostics.
// It is only valid for the verified
// 1.0.0 executable, synchronized world 0 query thread, an immutable
// proposed point, and a freshly captured native filter binding. World
// locking remains the responsibility of the caller.
inline HssOrderedPipelineResult hss_run_bound_ordered_pipeline(
    platform::IMemory& mem,uptr base,uptr world,const HssFilterBinding& binding,
    const std::array<u8,0x38>& live,const HssOverlapRequest& req,
    HssOrderedWorkspace& scratch,bool diagnose_motion=false,
    const HssOverlapResult* preflight=nullptr) noexcept {
  HssOrderedPipelineResult out{};
  const auto reject=[&](HssPipelineGate gate) {
    out.status=HssPipelineStatus::BindingFailed; out.gate=gate; return out;
  };
  if (!base || !world) return reject(HssPipelineGate::Request);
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
  std::array<HssRejectedMotionTrace,2> rejected_motion{};
  u32 motion_rejected=0,motion_copied=0;
  bool residual_overlap_conflict=false;
  out=hss_run_ordered_pipeline(mem,*bodies,*narrow,binding,live,req,*source,
      *minimum,route->sort_mode,route->capacity,scratch,
      [&](u64 id,uptr body,uptr wrapper,HssTargetTrace& trace) noexcept {
        HssTargetMotion motion{};
        const auto target=hss_read_ordered_target(mem,base,*bodies,*source,id,body,wrapper,get_shape,trace,
                                                 diagnose_motion?&motion:nullptr,!req.verify_stored_point);
        if (trace.angular_tolerance_used && preflight &&
            hss_residual_overlap_conflict(*preflight,id)) residual_overlap_conflict=true;
        if (diagnose_motion && !target && trace.detail==HssTargetDetail::Motion) {
          ++motion_rejected;
          bool duplicate=false;
          for (u32 i=0;i<motion_copied;++i) duplicate|=rejected_motion[i].id==id;
          if (!duplicate && motion_copied<rejected_motion.size())
            rejected_motion[motion_copied++]=hss_snapshot_rejected_motion(mem,base,id,body,wrapper,motion);
        }
        return target;
      },
      [&](const HssNativeShapeRef& ref,u32 key) noexcept {
        return hss_read_contact_material(mem,get,ref,key);
      });
  out.motion_rejected=motion_rejected;
  out.motion_copied=motion_copied;
  out.motion_traces=rejected_motion;
  out.approximate_contact|=residual_overlap_conflict;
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
