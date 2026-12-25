#pragma once

#include "game/hss_native_body_query.hpp"

namespace gz::game {

// Verified 1.0.0 stationary per-target route. These functions are used
// only with fresh private context/collectors, never the live pair set.
inline constexpr u32 kHssNarrowCall=0x16f18e8;
inline constexpr u32 kHssNarrowContextCtor=0x48b9f4;
inline constexpr u32 kHssNarrowContextRelease=0x385624;
inline constexpr u32 kHssNarrowCollectorVt=0x4bed630;
inline constexpr u32 kHssNarrowCollectorAdd=0x3847a0;
inline constexpr usize kHssNarrowInlineCapacity=10;
inline constexpr usize kHssNarrowCopyCapacity=32;

using HssNarrowContextCtor=void(*)(void*) noexcept;
using HssNarrowContextRelease=void(*)(uptr) noexcept;
using HssNarrowCall=void(*)(void*,const void*,const void*,uptr,const void*,const void*,void*,void*) noexcept;

struct HssNarrowApi {
  uptr allocator=0, collector_vt=0;
  HssNarrowContextCtor construct=nullptr;
  HssNarrowContextRelease release=nullptr;
  HssNarrowCall query=nullptr;
  HssBodyAllocatorFree free=nullptr;
};

// Native methods are left intact: the derived add method includes
// triangle/normal filtering, then native all-hit append and growth.
inline std::optional<HssNarrowApi> hss_bind_narrow_api(
    platform::IMemory& mem,uptr base,const HssOrderedBodyApi& body_api) noexcept {
  if (!base || !body_api.allocator || !body_api.free ||
      reinterpret_cast<uptr>(body_api.free)!=base+kHssBodyAllocatorFree)
    return std::nullopt;
  constexpr std::array<u32,8> slots{
      0x1682864,0x39bc710,0x39bc7a0,0x39bc850,
      0x19604fc,0x16e9f68,kHssNarrowCollectorAdd,0x16e9f64};
  for (usize i=0;i<slots.size();++i) {
    const auto p=mem.read_ptr(base+kHssNarrowCollectorVt+i*8);
    if (!p.has_value() || p.value()!=base+slots[i]) return std::nullopt;
  }
  return HssNarrowApi{body_api.allocator,base+kHssNarrowCollectorVt,
      reinterpret_cast<HssNarrowContextCtor>(base+kHssNarrowContextCtor),
      reinterpret_cast<HssNarrowContextRelease>(base+kHssNarrowContextRelease),
      reinterpret_cast<HssNarrowCall>(base+kHssNarrowCall),body_api.free};
}

// These borrowed immutable shape pointers must come from the verified
// live source/target getters. The caller must resolve them in the same
// locked world; this adapter does not invent a replacement mesh.
struct HssNarrowTarget {
  uptr world=0, dispatch=0, body=0, wrapper=0, source_shape=0,target_shape=0;
  u64 body_id=0;
  u16 filter16=0;
  u32 filter32=0;
  Mat34 matrix{};
};

// Read only the target fields the native route uses. In particular the
// collector's target ID comes from wrapper+0x78 -> +8, not from a
// truncated closest-points hit record. Verify identity independently
// before passing this target to a live call.
inline std::optional<HssNarrowTarget> hss_read_narrow_target(
    platform::IMemory& mem,uptr world,uptr body,uptr wrapper,
    uptr source_shape,uptr target_shape) noexcept {
  if (!world || !body || !wrapper || !source_shape || !target_shape)
    return std::nullopt;
  const auto dispatch=mem.read_ptr(world+0xc00);
  const auto owner=mem.read_ptr(body+0xb8);
  const auto filter16=mem.read<u16>(body+0x8e);
  const auto filter32=mem.read<u32>(body+0x90);
  const auto matrix=mem.read<Mat34>(wrapper+0x80);
  const auto identity=mem.read_ptr(wrapper+0x78);
  if (!dispatch.has_value() || !dispatch.value() ||
      !owner.has_value() || owner.value()!=wrapper ||
      !filter16.has_value() || !filter32.has_value() || !matrix.has_value() ||
      !identity.has_value() || !identity.value()) return std::nullopt;
  const auto id=mem.read<u64>(identity.value()+8);
  if (!id.has_value()) return std::nullopt;
  return HssNarrowTarget{world,dispatch.value(),body,wrapper,source_shape,target_shape,
      id.value(),filter16.value(),filter32.value(),matrix.value()};
}

// Matrix multiply on the native route uses separate single precision
// mul/add instructions. Volatile temporaries avoid FMA contraction on
// AArch64 when the mod is later built with the normal target flags.
inline f32 hss_narrow_dot(f32 a,f32 b,f32 c, Vec3 p) noexcept {
  volatile f32 x=a*p.x, y=b*p.y, z=c*p.z;
  volatile f32 xy=x+y;
  return xy+z;
}
inline bool hss_narrow_rigid(const Mat34& m) noexcept {
  for (usize i=0;i<3;++i) {
    if (!Vec3{m.m[i][0],m.m[i][1],m.m[i][2]}.bounded(1.001f) ||
        !(m.m[i][3]>-99999.0f && m.m[i][3]<99999.0f)) return false;
  }
  const Vec3 a{m.m[0][0],m.m[0][1],m.m[0][2]};
  const Vec3 b{m.m[1][0],m.m[1][1],m.m[1][2]};
  const Vec3 c{m.m[2][0],m.m[2][1],m.m[2][2]};
  const auto small=[](f32 x) { return x>-0.002f && x<0.002f; };
  return small(a.dot(a)-1) && small(b.dot(b)-1) && small(c.dot(c)-1) &&
    small(a.dot(b)) && small(a.dot(c)) && small(b.dot(c)) && small(a.cross(b).dot(c)-1);
}

// A stationary identity-oriented HSS capsule only. This value object
// has no self-referential pointers; patch descriptor pointers only
// after placing the object in its final call frame.
struct alignas(32) HssNarrowInputs {
  alignas(32) std::array<u8,0xe0> query{};
  alignas(32) std::array<u8,0x70> source{}, target{};
  alignas(32) std::array<f32,20> source_transform{},target_transform{};
  alignas(16) std::array<u8,0x10> target_filter{};
  void bind_transforms() noexcept {
    store_le<uptr>(source.data()+0x20,reinterpret_cast<uptr>(source_transform.data()));
    store_le<uptr>(target.data()+0x20,reinterpret_cast<uptr>(target_transform.data()));
  }
};

inline std::optional<HssNarrowInputs> hss_make_stationary_narrow_inputs(
    const HssFilterBinding& binding,const std::array<u8,0x38>& live,
    uptr bullet,uptr set,const HssOverlapRequest& req,const HssNarrowTarget& t) noexcept {
  if (!req.valid() || !binding.matches(live,bullet,set) ||
      load_le<u32>(live.data()+0x10)!=0xffffu ||
      load_le<u32>(live.data()+0x14)!=1u ||
      load_le<u32>(live.data()+0x20)!=0x00fb0001u ||
      !t.world || !t.dispatch || !t.body || !t.wrapper ||
      !t.source_shape || !t.target_shape || !hss_narrow_rigid(t.matrix))
    return std::nullopt;
  HssNarrowInputs in{};
  const auto& m=t.matrix.m;
  const Vec3 delta=req.center-Vec3{m[0][3],m[1][3],m[2][3]};
  const Vec3 local{
    hss_narrow_dot(m[0][0],m[1][0],m[2][0],delta),
    hss_narrow_dot(m[0][1],m[1][1],m[2][1],delta),
    hss_narrow_dot(m[0][2],m[1][2],m[2][2],delta)};
  // Preserve the native reconstruction (R * local + T) rather than
  // substituting the original world center: single precision can differ.
  const Vec3 center{
    hss_narrow_dot(m[0][0],m[0][1],m[0][2],local)+m[0][3],
    hss_narrow_dot(m[1][0],m[1][1],m[1][2],local)+m[1][3],
    hss_narrow_dot(m[2][0],m[2][1],m[2][2],local)+m[2][3]};
  if (!local.bounded(200000.0f) || !center.bounded(99999.0f)) return std::nullopt;
  auto* q=in.query.data();
  store_le<uptr>(q,binding.filter);
  store_le<uptr>(q+8,binding.codec);
  store_le<u32>(q+0x10,0xffffu);
  store_le<u32>(q+0x14,4);
  store_le<uptr>(q+0x18,binding.bullet);
  store_le<u32>(q+0x20,0x00fb0001u);
  store_le<uptr>(q+0x28,t.source_shape);
  store_le<f64>(q+0x40,f64(local.x));
  store_le<f64>(q+0x48,f64(local.y));
  store_le<f64>(q+0x50,f64(local.z));
  // Native SIMD scratch fourth lane, not a homogeneous coordinate.
  store_le<f64>(q+0x58,f64(m[1][2]*delta.x));
  // +0x60..0x70 local motion delta is zero for a stationary shot.
  store_le<f64>(q+0x78,1.0);
  for (usize i=0;i<3;++i) store_le<u32>(q+0x80+i*4,0x7f7fffeeu);
  store_le<u32>(q+0xa0,0x3a83126fu);
  store_le<u64>(q+0xa8,0x10000000000ull);
  // Native finite upper-value bit pattern.
  store_le<u64>(q+0xb8,0x7f7fffee00000000ull);
  auto init_desc=[](auto& d,uptr body,uptr shape) {
    store_le<uptr>(d.data(),body);
    store_le<uptr>(d.data()+8,shape);
    store_le<u32>(d.data()+0x18,0xffffffffu);
    for (usize i=0;i<4;++i) store_le<f32>(d.data()+0x40+i*4,1.0f);
  };
  init_desc(in.source,0,t.source_shape);
  init_desc(in.target,t.body,t.target_shape);
  in.source_transform={1,0,0,0,0,1,0,0,0,0,1,0,
    center.x,center.y,center.z,1,0,0,0,0};
  for (usize i=0;i<3;++i) {
    for (usize j=0;j<3;++j) in.target_transform[i*4+j]=m[j][i];
    in.target_transform[12+i]=m[i][3];
  }
  in.target_transform[15]=1.0f;
  store_le<u16>(in.target_filter.data(),t.filter16);
  store_le<u32>(in.target_filter.data()+4,t.filter32);
  store_le<uptr>(in.target_filter.data()+8,t.wrapper);
  return in;
}

// Exact collector footprint, including its inline ten 0xa0-byte
// records and the derived filter's world/ID/flag fields after them.
// Do not move an initialized collector (it contains an inline pointer).
struct alignas(32) HssNarrowCollector {
  alignas(32) std::array<u8,0x6a0+0x20> bytes{};
  void init(uptr vt,uptr world,u64 body_id,bool second) noexcept {
    bytes.fill(0);
    store_le<uptr>(bytes.data(),vt);
    store_le<u16>(bytes.data()+8,0x40);
    store_le<u64>(bytes.data()+0x10,0x43effffe00000000ull);
    store_le<uptr>(bytes.data()+0x20,inline_data());
    store_le<u32>(bytes.data()+0x2c,0x80000000u|u32(kHssNarrowInlineCapacity));
    store_le<uptr>(bytes.data()+0x670,world);
    store_le<u64>(bytes.data()+0x678,body_id);
    store_le<u32>(bytes.data()+0x680,second?0x01000001u:1u);
    std::memset(bytes.data()+0x6a0,0xa5,0x20);
  }
  uptr inline_data() const noexcept { return reinterpret_cast<uptr>(bytes.data()+0x30); }
};
enum class HssNarrowStatus : u8 { Incompatible, Complete, TooMany, InvalidContext, InvalidCollector, Unreadable };
struct HssNarrowList {
  HssNarrowStatus status=HssNarrowStatus::Incompatible;
  usize count=0;
  std::array<HssHitBytes,kHssNarrowCopyCapacity> records{};
  void reset() noexcept { status=HssNarrowStatus::Incompatible; count=0; }
  std::span<const HssHitBytes> hits() const noexcept {
    if (status!=HssNarrowStatus::Complete || count>records.size()) return {};
    return {records.data(),count};
  }
};
struct HssNarrowResult {
  HssNarrowStatus status=HssNarrowStatus::Incompatible;
  // Native processing visits x7 first, then x6, for each target.
  HssNarrowList first{},second{};
  void reset() noexcept {
    status=HssNarrowStatus::Incompatible;
    first.reset(); second.reset();
  }
};

// Address-stable scratch. A caller must exclusively own this object for
// the whole query and consumption of result; no initialized collector
// is moved or copied. All native pointers are cleared before reuse.
struct alignas(32) HssNarrowWorkspace {
  alignas(32) std::array<u8,0x30+0x20> context{};
  HssNarrowCollector x6{},x7{};
  HssNarrowResult result{};
  HssNarrowWorkspace()=default;
  HssNarrowWorkspace(const HssNarrowWorkspace&)=delete;
  HssNarrowWorkspace& operator=(const HssNarrowWorkspace&)=delete;
};

// Copy and release a single native result list. A valid grown heap
// allocation is reclaimed even when the copy is too large or fails.
// Never free inline or foreign storage. No partial list is usable.
inline void hss_finish_narrow_collector(
    platform::IMemory& mem,HssNarrowCollector& col,const HssNarrowApi& api,
    HssNarrowList& result,const HssNarrowCollector* other=nullptr) noexcept {
  result.reset();
  auto* c=col.bytes.data();
  const uptr data=load_le<uptr>(c+0x20);
  const i32 count=load_le<i32>(c+0x28);
  const u32 flags=load_le<u32>(c+0x2c);
  const u32 cap=flags&0x7fffffffu;
  const bool heap=(flags&0x80000000u)==0;
  const usize alloc_bytes=usize(cap)*sizeof(HssHitBytes);
  const uptr begin=reinterpret_cast<uptr>(c),end=begin+col.bytes.size();
  const bool inline_ok=!heap && data==col.inline_data() && cap==kHssNarrowInlineCapacity;
  const uptr other_begin=other?reinterpret_cast<uptr>(other->bytes.data()):0;
  const uptr other_end=other_begin+(other?other->bytes.size():0);
  const uptr other_data=other?load_le<uptr>(other->bytes.data()+0x20):0;
  const u32 other_flags=other?load_le<u32>(other->bytes.data()+0x2c):0;
  const usize other_bytes=usize(other_flags&0x7fffffffu)*sizeof(HssHitBytes);
  const bool other_heap=other && !(other_flags&0x80000000u) && other_data!=0;
  const bool other_range_ok=!other_heap || (other_data<=std::numeric_limits<uptr>::max()-other_bytes &&
      data<=std::numeric_limits<uptr>::max()-alloc_bytes &&
      (data+alloc_bytes<=other_data || data>=other_data+other_bytes));
  const bool heap_ok=heap && api.free && api.allocator && data>=0x1000u && !(data&7u) &&
    cap>kHssNarrowInlineCapacity && cap<=65536u &&
    data<=std::numeric_limits<uptr>::max()-alloc_bytes &&
    (data+alloc_bytes<=begin || data>=end) &&
    (!other || data+alloc_bytes<=other_begin || data>=other_end) &&
    other_range_ok &&
    mem.is_mapped(data,alloc_bytes,platform::MemPerm::Read);
  bool guard=true;
  for (usize i=0x6a0;i<col.bytes.size();++i) guard &= c[i]==0xa5;
  if (!(inline_ok||heap_ok) || !guard || load_le<uptr>(c)!=api.collector_vt ||
      count<0 || u32(count)>cap || count!=load_le<i32>(c+0xc)) {
    result.status=HssNarrowStatus::InvalidCollector;
  } else {
    result.count=usize(count);
    if (result.count>result.records.size()) result.status=HssNarrowStatus::TooMany;
    else if (!count) result.status=HssNarrowStatus::Complete;
    else if (inline_ok) {
      std::memcpy(result.records.data(),c+0x30,result.count*sizeof(HssHitBytes));
      result.status=HssNarrowStatus::Complete;
    } else if (mem.read_bytes(data,bytes_of(result.records.data(),result.count*sizeof(HssHitBytes))).has_value())
      result.status=HssNarrowStatus::Complete;
    else result.status=HssNarrowStatus::Unreadable;
  }
  store_le<i32>(c+0x28,0);
  if (heap_ok) api.free(api.allocator,data,alloc_bytes);
}

// Fresh query context borrows only the world's dispatch table. The
// native constructor creates two reference-counted scratch objects,
// released in native order unless context+0x2c bit 0 transfers ownership.
// The native narrow method itself never inserts into the live pair set;
// that happens afterward in its caller, which we deliberately omit.
inline const HssNarrowResult& hss_run_stationary_narrow_into(
    platform::IMemory& mem,const HssNarrowApi& api,
    HssNarrowInputs& in,const HssNarrowTarget& target,HssNarrowWorkspace& scratch) noexcept {
  auto& result=scratch.result;
  result.reset();
  auto& context=scratch.context;
  auto& x6=scratch.x6;
  auto& x7=scratch.x7;
  // Only native payload/metadata, not the large copied-hit array, needs
  // clearing. Invalid lists expose zero records, even on workspace reuse.
  context.fill(0);
  x6.bytes.fill(0); x7.bytes.fill(0);
  struct ClearNativeStorage {
    HssNarrowWorkspace& w;
    ~ClearNativeStorage() {
      w.context.fill(0); w.x6.bytes.fill(0); w.x7.bytes.fill(0);
    }
  } clear{scratch};
  if (!api.construct || !api.release || !api.query || !api.free ||
      !api.allocator || !api.collector_vt || !target.dispatch || !target.world ||
      load_le<uptr>(in.query.data()+0x28)!=target.source_shape ||
      load_le<uptr>(in.source.data()+8)!=target.source_shape ||
      load_le<uptr>(in.target.data())!=target.body ||
      load_le<uptr>(in.target.data()+8)!=target.target_shape ||
      load_le<uptr>(in.target_filter.data()+8)!=target.wrapper ||
      load_le<u32>(in.query.data()+0x14)!=4)
    return result;
  std::memset(context.data()+0x30,0xa5,0x20);
  api.construct(context.data());
  const auto context_ok=[&]() {
    for (usize i=0x30;i<context.size();++i) if (context[i]!=0xa5) return false;
    return true;
  };
  const auto scratch_valid=[&](uptr obj) {
    return obj>=0x1000u && !(obj&7u) && mem.is_mapped(obj,0x18,platform::MemPerm::Read);
  };
  const auto release_context=[&]() {
    if (context[0x2c]&1u) return true;
    if (load_le<uptr>(context.data()+8)==load_le<uptr>(context.data()+0x10)) return false;
    bool okay=true;
    for (usize offset:{usize{8},usize{0x10}}) {
      const uptr obj=load_le<uptr>(context.data()+offset);
      if (scratch_valid(obj))
        api.release(obj);
      else okay=false;
    }
    return okay;
  };
  if (!context_ok() || (context[0x2c]&1u) ||
      !scratch_valid(load_le<uptr>(context.data()+8)) ||
      !scratch_valid(load_le<uptr>(context.data()+0x10)) ||
      load_le<uptr>(context.data()+8)==load_le<uptr>(context.data()+0x10)) {
    if (context_ok()) release_context();
    result.status=HssNarrowStatus::InvalidContext; return result;
  }
  store_le<uptr>(context.data(),target.dispatch);
  in.bind_transforms();
  x6.init(api.collector_vt,target.world,target.body_id,false);
  x7.init(api.collector_vt,target.world,target.body_id,true);
  api.query(context.data(),in.query.data(),in.source.data(),target.target_shape,
       in.target_filter.data(),in.target.data(),x6.bytes.data(),x7.bytes.data());
  const bool context_valid=context_ok() && release_context();
  hss_finish_narrow_collector(mem,x7,api,result.first,&x6);
  hss_finish_narrow_collector(mem,x6,api,result.second,&x7);
  if (!context_valid) result.status=HssNarrowStatus::InvalidContext;
  else if (result.first.status==HssNarrowStatus::InvalidCollector ||
           result.second.status==HssNarrowStatus::InvalidCollector)
    result.status=HssNarrowStatus::InvalidCollector;
  else if (result.first.status==HssNarrowStatus::Unreadable ||
           result.second.status==HssNarrowStatus::Unreadable)
    result.status=HssNarrowStatus::Unreadable;
  else if (result.first.status!=HssNarrowStatus::Complete) result.status=result.first.status;
  else result.status=result.second.status;
  if (result.status!=HssNarrowStatus::Complete) {
    // All-or-nothing: no downstream prediction may consume a partial pair.
    result.first.reset(); result.second.reset();
  }
  return result;
}


// Value-returning convenience for offline tests. The live path always
// supplies its own address-stable workspace to avoid query-thread stack use.
inline HssNarrowResult hss_run_stationary_narrow(
    platform::IMemory& mem,const HssNarrowApi& api,
    HssNarrowInputs& in,const HssNarrowTarget& target) noexcept {
  HssNarrowWorkspace scratch{};
  return hss_run_stationary_narrow_into(mem,api,in,target,scratch);
}

}  // namespace gz::game
