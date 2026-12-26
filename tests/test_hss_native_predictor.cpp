// Exercise observer geometry with native-shaped argument buffers and fake
// patch slots. The ARM64 branches themselves are checked separately.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string_view>

#include "fakes/fake_log.hpp"
#include "game/builds.hpp"
#include "game/env.hpp"
#include "game/hss_native_predictor.hpp"
#include "game/hss_native_broadphase.hpp"
#include "game/hss_native_body_query.hpp"
#include "game/hss_native_narrow.hpp"
#include "game/hss_native_pipeline.hpp"
#include "game/hss_aim_stability.hpp"

using namespace gz;
using namespace gz::game;

namespace {
constexpr uptr test_capsule_vt = 0x1000, test_collector_vt = 0x2000, test_world = 0x3000;
unsigned test_ctor_calls=0, test_query_calls=0;
unsigned all_wanted=0;
f32 expected_radius=0.075f;
bool expect_all=false;
uptr expected_context=0x8000;
u32 expected_filter_mode=1;
enum class MockMode { Hit, Miss, BadCount, BadShape, BadGuard, BadDistance, NearOnly };
MockMode mock_mode=MockMode::Hit;
void fake_capsule_ctor(void* data,const Vec4* a,const Vec4* b,u32 mode,f32 radius) noexcept {
  ++test_ctor_calls;
  auto* p=static_cast<u8*>(data);
  assert(mode==1 && radius==expected_radius && a->z==0.2f && b->z==0.0f);
  store_le<uptr>(p,test_capsule_vt);
  store_le<u64>(p+8,0xffffffffull);
  store_le<u64>(p+0x10,1ull);
  store_le<u32>(p+0x18,0x00410102u);
  store_le<u32>(p+0x38,0x48u);
  store_le<u32>(p+0x3c,2u);
  store_le<f32>(p+0x68,radius);
  store_le<u64>(p+0x70,0x30u);
  std::memcpy(p+0x80,a,12);
  std::memcpy(p+0x8c,b,12);
  if (mock_mode==MockMode::BadShape) store_le<u32>(p+0x3c,3u);
}
void fake_closest(uptr world,const void* query,const void* transform,void* collector) noexcept {
  ++test_query_calls;
  const auto* q=static_cast<const u8*>(query);
  const auto* t=static_cast<const f32*>(transform);
  auto* c=static_cast<u8*>(collector);
  assert(world==test_world && load_le<uptr>(q)==0x6000 && load_le<uptr>(q+8)==0x7000 &&
    load_le<u32>(q+0x14)==expected_filter_mode && load_le<uptr>(q+0x18)==expected_context && load_le<u32>(q+0x20)==0x00fb0001u && load_le<u32>(q+0x34)==0xffffffffu);
  const auto* shape=reinterpret_cast<const u8*>(load_le<uptr>(q+0x28));
  assert(shape && reinterpret_cast<uptr>(shape)!=0x9000 && load_le<uptr>(shape)==test_capsule_vt);
  assert(t[0]==1 && t[5]==1 && t[10]==1 && t[12]==1 && t[13]==2 && t[14]==3);
  if (expect_all) {
    assert(load_le<u32>(q+0x14)==4u);
    const auto* vt=reinterpret_cast<const uptr*>(load_le<uptr>(c));
    assert(vt[6]==reinterpret_cast<uptr>(&hss_bounded_add));
    assert(load_le<u64>(c+0x10)==0x43effffe00000000ull);
    const auto add=reinterpret_cast<void(*)(void*,const void*) noexcept>(vt[6]);
    for (unsigned n=0;n<all_wanted;++n) {
      HssHitBytes hit{};
      store_le<f64>(hit.data()+0x28,-0.01);
      store_le<u32>(hit.data()+0x58,0x01000000u+n);
      store_le<u32>(hit.data()+0x68,0x1000u+n);
      add(c,hit.data());
    }
    if (mock_mode==MockMode::BadGuard) c[0xc0]=0;
    return;
  }
  assert(load_le<uptr>(c)==test_collector_vt && load_le<u64>(c+0x10)==0x43effffe00000000ull);
  const f32 margin=load_le<f32>(q+0x30);
  assert(margin==0.0f || margin==0.05f);
  if (mock_mode==MockMode::Miss || (mock_mode==MockMode::NearOnly && margin==0.0f)) return;
  store_le<i32>(c+0xc,mock_mode==MockMode::BadCount?2:1);
  store_le<f64>(c+0x20+0x10,1.0);
  store_le<f64>(c+0x20+0x28,mock_mode==MockMode::BadDistance?1000.0:mock_mode==MockMode::NearOnly?0.02:-0.01);
  store_le<u32>(c+0x20+0x68,0xabcd);
  if (mock_mode==MockMode::BadGuard) c[0xc0]=0;
}
void test_private_overlap() {
  using Status=HssOverlapResult::Status;
  std::array<u8,0x38> q{};
  store_le<uptr>(q.data(),0x6000);
  store_le<uptr>(q.data()+8,0x7000);
  store_le<u32>(q.data()+0x10,0xffffu);
  store_le<u32>(q.data()+0x14,1u);
  store_le<uptr>(q.data()+0x18,0x8000);
  store_le<u32>(q.data()+0x20,0x00fb0001u);
  store_le<uptr>(q.data()+0x28,0x9000);
  store_le<u32>(q.data()+0x34,0xffffffffu);
  const auto original=q;
  HssOverlapRequest req{{1,2,3},0.075f,0.2f,1};
  auto run=[&](f32 margin=0.0f) { return hss_run_private_overlap(fake_capsule_ctor,fake_closest,
      test_world,test_capsule_vt,test_collector_vt,q,req,margin); };
  auto r=run();
  assert(r.status==Status::Complete && r.count==1 &&
    load_le<f64>(r.hit.data()+0x28)==-0.01 && load_le<u32>(r.hit.data()+0x68)==0xabcd);
  mock_mode=MockMode::Miss;
  r=run(); assert(r.status==Status::Complete && r.count==0);
  mock_mode=MockMode::BadCount;
  assert(run().status==Status::BadCollector);
  mock_mode=MockMode::BadGuard;
  assert(run().status==Status::BadCollector);
  mock_mode=MockMode::BadDistance;
  assert(run().status==Status::BadCollector);
  mock_mode=MockMode::BadShape;
  assert(run().status==Status::BadShape);
  assert(test_ctor_calls==6 && test_query_calls==5 && q==original);
  store_le<u32>(q.data()+0x14,2u);
  assert(run().status==Status::Incompatible && test_ctor_calls==6);
  q=original;
  req.radius=0.0f;
  assert(run().status==Status::Incompatible && test_ctor_calls==6);
  req.radius=0.075f;
  mock_mode=MockMode::NearOnly;
  r=run(); assert(r.status==Status::Complete && r.count==0);
  r=run(0.05f); assert(r.status==Status::Complete && r.count==1 && load_le<f64>(r.hit.data()+0x28)==0.02);
  assert(run(0.051f).status==Status::Incompatible && test_ctor_calls==8 && q==original);
  // Genuine bullet context must match actual narrow input and the live
  // watch; only then may a separate query use the same filter/codec.
  auto genuine=q;
  store_le<u32>(genuine.data()+0x14,4u);
  store_le<uptr>(genuine.data()+0x18,0x123000u);
  const auto binding=hss_capture_filter(genuine,0x123000,0x321000,0x123000);
  assert(binding.matches(q,0x123000,0x321000));
  assert(!binding.matches(q,0x124000,0x321000));
  assert(!binding.matches(q,0x123000,0x322000));
  assert(!hss_capture_filter(genuine,0x123000,0x321000,0x124000).bullet);
  assert(!hss_capture_filter(q,0x123000,0x321000,0x123000).bullet);
  auto other=q; store_le<uptr>(other.data()+8,0x7777u);
  assert(!binding.matches(other,0x123000,0x321000));
  // Verified stationary broadphase geometry and private AABB request.
  const auto bounds=hss_stationary_broadphase_bounds(req,0.05f);
  assert(bounds && bounds->min.x==1.0f-0.075f &&
    bounds->min.y==2.0f-0.075f && bounds->min.z==3.0f-0.075f &&
    bounds->max.x==1.0f+0.075f && bounds->max.y==2.0f+0.075f &&
    bounds->max.z==3.0f+(0.2f+0.075f));
  const auto widened=hss_stationary_broadphase_bounds(req,0.1f);
  assert(widened && widened->min.x==0.9f && widened->max.z==3.0f+(0.2f+0.1f));
  assert(!hss_stationary_broadphase_bounds(req,-1.0f));
  const auto body_query=hss_make_stationary_body_query(binding,q,binding.bullet,binding.set,req,0.05f);
  assert(body_query && load_le<uptr>(body_query->data())==binding.filter &&
    load_le<uptr>(body_query->data()+8)==binding.codec &&
    load_le<u32>(body_query->data()+0x14)==4u &&
    load_le<uptr>(body_query->data()+0x18)==binding.bullet &&
    load_le<f32>(body_query->data()+0x30)==bounds->min.x &&
    load_le<f32>(body_query->data()+0x48)==bounds->max.z &&
    load_le<f32>(body_query->data()+0x3c)==0.0f &&
    load_le<f32>(body_query->data()+0x4c)==0.0f && q==original);
  assert(!hss_make_stationary_body_query(binding,q,0x9999u,binding.set,req,0.05f));
  assert(!hss_make_stationary_body_query(binding,other,binding.bullet,binding.set,req,0.05f));
  expected_context=binding.bullet; expected_filter_mode=4;
  mock_mode=MockMode::Hit;
  r=hss_run_private_overlap(fake_capsule_ctor,fake_closest,test_world,test_capsule_vt,
      test_collector_vt,q,req,0.0f,binding.bullet);
  assert(r.status==Status::Complete && r.count==1 && q==original);
  // Bounded all-hit path copies multiple raw records and never changes
  // the original vtable, pointer, query, or threshold.
  const std::array<uptr,10> native_all{0,0,1,2,3,4,5,6,7,8};
  const auto av=reinterpret_cast<uptr>(native_all.data()+2);
  expect_all=true;
  all_wanted=3;
  const auto run_all=[&] { return hss_run_private_overlap(fake_capsule_ctor,fake_closest,
      test_world,test_capsule_vt,test_collector_vt,q,req,0.0f,binding.bullet,av); };
  r=run_all();
  assert(r.status==Status::Complete && r.count==3 && !r.truncated &&
    load_le<u32>(r.all[0].data()+0x58)==0x01000000u &&
    load_le<u32>(r.all[2].data()+0x68)==0x1002 && native_all[8]==7 && q==original);
  const auto nominal_req=req;
  req.radius+=kHssMissGuardRadius;
  expected_radius=req.radius;
  r=run_all();
  assert(r.status==Status::Complete && r.count==3 && q==original);
  req=nominal_req;
  expected_radius=req.radius;
  all_wanted=kHssAllCapacity+4;
  r=run_all();
  assert(r.status==Status::Complete && r.count==i32(kHssAllCapacity) && r.truncated);
  all_wanted=0;
  r=run_all(); assert(r.status==Status::Complete && r.count==0 && !r.truncated);
  mock_mode=MockMode::BadGuard;
  assert(run_all().status==Status::BadCollector);
  expect_all=false; mock_mode=MockMode::Hit;
  expected_context=0x8000; expected_filter_mode=1;
  // A fresh actual point bypasses the aim throttle but never runs twice
  // per world, expires after twenty frames, and still obeys frame wrap.
  req.frame=100;
  assert(hss_overlap_due(req,100,97,~0u));
  assert(!hss_overlap_due(req,100,97,~0u,kHssOrderedAimInterval));
  assert(hss_overlap_due(req,100,94,~0u,kHssOrderedAimInterval));
  assert(!hss_overlap_due(req,100,98,~0u));
  assert(!hss_overlap_due(req,100,99,~0u));
  assert(!hss_overlap_due(req,103,70,~0u));
  req.verify_stored_point=true;
  assert(hss_overlap_due(req,100,99,~0u));
  assert(hss_overlap_due(req,100,99,~0u,kHssOrderedAimInterval));
  assert(hss_overlap_due(req,120,99,~0u));
  assert(!hss_overlap_due(req,121,99,~0u));
  assert(!hss_overlap_due(req,101,99,100));
  req.frame=~0u-2;
  assert(hss_overlap_due(req,1,0,~0u));
  // Exhaust all byte +0xD values and every orientation/skip combination.
  // Unrelated bits in the word cannot influence the native predicate.
  for (u32 b=0;b<256;++b) {
    const bool expected=(b&0x11u)!=0;
    assert(hss_native_material_hookable(b<<8)==expected);
    assert(hss_native_material_hookable((b<<8)|0xffff00ffu)==expected);
  }
  for (u32 entry=0;entry<256;++entry) {
    for (u32 pair : {0u,4u,0x803u,0x807u})
      assert(hss_native_pair_eligible(u8(entry),u16(pair))==
        ((entry&2u)==0 && (pair&4u)==0));
    assert(hss_native_pair_material_offset(u8(entry))==
      ((entry&1u)?0x38u:0x28u));
  }
  using Kind=HssHitKind;
  using Result=HssAimContact;
  const std::array<HssMaterialHit,3> hits{{
    {Kind::Self,1,{}},{Kind::Other,2,0x0100u},{Kind::Other,2,0u}}};
  assert(hss_classify_materials(hits,false)==Result::Mixed);
  auto reversed=hits;
  std::swap(reversed[1],reversed[2]);
  assert(hss_classify_materials(reversed,false)==Result::Mixed);
  assert(hss_classify_materials(hits,true)==Result::Unknown);
  reversed[2].body=3;
  assert(hss_classify_materials(reversed,false)==Result::Mixed);
  reversed[2].flags=0u;
  assert(hss_classify_materials(reversed,false)==Result::Clank);
  reversed[2].flags.reset();
  assert(hss_classify_materials(reversed,false)==Result::Unknown);
  reversed[2].kind=Kind::Unresolved;
  assert(hss_classify_materials(reversed,false)==Result::Unknown);
  assert(hss_classify_materials(std::span{hits}.first(1),false)==Result::Miss);
  assert(hss_classify_materials({},false)==Result::Miss);
  assert(hss_guard_miss(Result::Miss,HssMissGuard::Clear,false)==Result::Miss);
  assert(hss_guard_miss(Result::Miss,HssMissGuard::NearSurface,false)==Result::Near);
  assert(hss_guard_miss(Result::Miss,HssMissGuard::Unresolved,false)==Result::Unknown);
  assert(hss_guard_miss(Result::Miss,HssMissGuard::NotRun,false)==Result::Unknown);
  assert(hss_guard_miss(Result::Miss,HssMissGuard::NotRun,true)==Result::Miss);
  assert(hss_guard_miss(Result::Mixed,HssMissGuard::Clear,false)==Result::Mixed);
  assert(hss_guard_miss(Result::Hookable,HssMissGuard::NotRun,false)==Result::Hookable);
  std::puts("hss private overlap: exact/margin, hit/miss, invalid layout/count/distance/guard, immutable query and actual timing passed");
}

// Exercise the private array lifetime without calling game code.
constexpr uptr body_data=0x800000, body_world=0x20000, body_allocator=0x30000;
constexpr uptr body_base=0x10000000, body_vt=0x40000, allocator_vt=0x50000;
constexpr uptr cfg_holder=0x60000,cfg_mgr=0x70000,cfg=0x80000;
struct BodyMemory final : platform::IMemory {
  std::array<u64,256> ids{};
  bool mapped=true, fail_copy=false, wrong_free_slot=false;
  bool manager_null=false, config_null=false, config_unreadable=false;
  bool wrapper_null=false;
  f32 minimum=0.085f;
  void begin_frame() noexcept override {}
  bool is_mapped(uptr p,usize n,platform::MemPerms) noexcept override {
    return mapped && p==body_data && n<=sizeof(ids);
  }
  Result<void,platform::MemError> read_bytes(uptr p,std::span<u8> out) noexcept override {
    if (p==body_data && mapped && !fail_copy && out.size()<=sizeof(ids)) {
      std::memcpy(out.data(),ids.data(),out.size()); return {};
    }
    if (out.size()==8) {
      uptr value=0;
      if (p==body_world) value=body_vt;
      else if (p==body_vt+0x410) value=body_base+kHssWorldBodyQuery;
      else if (p==body_vt+0x118) value=body_base+kHssWorldBodyResolve;
      else if (p==body_base+kHssBodyAllocatorGlobal) value=body_allocator;
      else if (p==body_allocator) value=allocator_vt;
      else if (p==allocator_vt+0x20) value=body_base+kHssBodyAllocatorFree+4*wrong_free_slot;
      else if (p==body_base+kHssCapsuleConfigGlobal) value=cfg_holder;
      else if (p==cfg_holder) value=manager_null?0:cfg_mgr;
      else if (p==cfg_mgr+0xc0) value=config_null?0:cfg;
      else if (p==0x91000+0xb8) value=wrapper_null?0:0x92000;
      else if (p==0x93000+0xb8) value=0x94000;
      else return Err(platform::MemError::Unmapped);
      std::memcpy(out.data(),&value,8); return {};
    }
    if (p==cfg+0x22c && out.size()==4 && !config_unreadable) {
      std::memcpy(out.data(),&minimum,4); return {};
    }
    return Err(platform::MemError::Unmapped);
  }
  Result<void,platform::MemError> write_bytes(uptr,std::span<const u8>) noexcept override {
    assert(false); return Err(platform::MemError::NoPermission);
  }
};
HssNativeBodyArray fake_native_return{};
unsigned body_query_calls=0,body_free_calls=0;
usize freed_bytes=0;
void fake_body_query(uptr w,const void* q,HssNativeBodyArray* a) noexcept {
  assert(w==body_world && q && (reinterpret_cast<uptr>(q)&15u)==0);
  assert(a->data==0 && a->size==0 && a->capacity_flags==0x80000000u);
  ++body_query_calls;
  *a=fake_native_return;
}
uptr fake_body_resolve(uptr world,u64 id) noexcept {
  assert(world==body_world);
  if (id==0x8000000000000131ull) return 0x91000;
  if (id==0x0000000100000002ull) return 0x93000;
  return 0;
}
void fake_body_free(uptr a,uptr p,usize bytes) noexcept {
  assert(a==body_allocator && p==body_data);
  ++body_free_calls; freed_bytes=bytes;
}
void test_ordered_body_query() {
  using S=HssBodyQueryStatus;
  BodyMemory mem;
  const auto bound=hss_bind_ordered_body_api(mem,body_base,body_world);
  assert(bound && bound->world==body_world && bound->allocator==body_allocator &&
         reinterpret_cast<uptr>(bound->query)==body_base+kHssWorldBodyQuery &&
         reinterpret_cast<uptr>(bound->resolve)==body_base+kHssWorldBodyResolve);
  mem.wrong_free_slot=true;
  assert(!hss_bind_ordered_body_api(mem,body_base,body_world));
  mem.wrong_free_slot=false;
  assert(hss_read_capsule_minimum(mem,body_base)==mem.minimum);
  mem.manager_null=true; assert(hss_read_capsule_minimum(mem,body_base)==0.05f);
  mem.manager_null=false; mem.config_null=true;
  assert(hss_read_capsule_minimum(mem,body_base)==0.05f);
  mem.config_null=false; mem.config_unreadable=true;
  assert(!hss_read_capsule_minimum(mem,body_base));
  mem.config_unreadable=false; mem.minimum=-0.01f;
  assert(!hss_read_capsule_minimum(mem,body_base));

  const HssOrderedBodyApi api{body_world,body_allocator,fake_body_query,
                             fake_body_resolve,fake_body_free};
  std::array<u8,0x50> q{}; q[0x14]=4;
  const auto before=q;
  const auto run=[&](HssNativeBodyArray a) {
    fake_native_return=a;
    return hss_run_ordered_body_query(mem,api,q);
  };
  mem.ids[0]=0x8000000000000131ull;
  mem.ids[1]=0x0000000100000002ull;
  mem.ids[2]=mem.ids[0]; // exact duplicates are deliberately preserved
  auto r=run({body_data,3,16});
  assert(r.status==S::Complete && r.ordered_ids().size()==3 &&
      r.ordered_ids()[0]==mem.ids[0] && r.ordered_ids()[1]==mem.ids[1] &&
      r.ordered_ids()[2]==mem.ids[2] && body_free_calls==1 &&
      freed_bytes==16*8 && q==before);
  unsigned visits=0;
  const auto visit=[&](u64 id,uptr body,uptr wrapper) noexcept {
    assert(visits<3 && id==mem.ids[visits]);
    assert(body==(visits==1?0x93000u:0x91000u) && wrapper==body+0x1000);
    ++visits; return true;
  };
  using V=HssBodyVisitStatus;
  assert(hss_visit_ordered_bodies(mem,api,r,visit)==V::Complete && visits==3);
  mem.wrapper_null=true;
  assert(hss_visit_ordered_bodies(mem,api,r,visit)==V::InvalidTarget && visits==3);
  mem.wrapper_null=false;
  assert(hss_visit_ordered_bodies(mem,api,r,[](u64,uptr,uptr) { return false; })==V::VisitorRejected);
  r=run({}); assert(r.status==S::Complete && r.ordered_ids().empty() && body_free_calls==1);
  r=run({body_data,0,16}); assert(r.status==S::Complete && body_free_calls==2);
  r=run({body_data,129,256}); assert(r.status==S::TooMany && r.count==129 &&
      r.ordered_ids().empty() && body_free_calls==3 && freed_bytes==256*8 && !r.faulted());
  assert(hss_visit_ordered_bodies(mem,api,r,visit)==V::Incomplete);
  r=run({body_data,-1,16}); assert(r.faulted() && r.ordered_ids().empty() && body_free_calls==4);
  r=run({body_data,17,16}); assert(r.faulted() && body_free_calls==5);
  r=run({body_data,3,0x80000010u}); assert(r.faulted() && body_free_calls==5);
  r=run({body_data,3,0}); assert(r.faulted() && body_free_calls==5);
  r=run({body_data+1,3,16}); assert(r.faulted() && body_free_calls==5);
  r=run({body_data,3,1u<<21}); assert(r.faulted() && body_free_calls==5);
  r=run({0,3,0}); assert(r.faulted() && body_free_calls==5);
  mem.mapped=false;
  r=run({body_data,3,16}); assert(r.faulted() && body_free_calls==5);
  mem.mapped=true; mem.fail_copy=true;
  r=run({body_data,3,16}); assert(r.status==S::Unreadable &&
      r.ordered_ids().empty() && body_free_calls==6);
  const unsigned calls=body_query_calls;
  r=hss_run_ordered_body_query(mem,{},q);
  assert(r.status==S::Incompatible && calls==body_query_calls && q==before);
  std::puts("hss ordered body query: binding, native radius, full ID order, duplicates, allocator and failure handling passed");
}

constexpr uptr narrow_world=0x20000, narrow_dispatch=0x21000, narrow_body=0x22000;
constexpr uptr narrow_wrapper=0x23000, narrow_identity=0x24000;
constexpr uptr narrow_source=0x25000, narrow_target=0x26000, narrow_vt=0x27000;
constexpr uptr narrow_scratch1=0x28000, narrow_scratch2=0x29000, narrow_heap=0x2a000;
constexpr u64 narrow_id=0x8000000000043210ull;
struct NarrowMemory final : platform::IMemory {
  std::array<u64,16> broad_ids{};

  std::array<HssHitBytes,64> heap{};
  Mat34 matrix{{{0,0,1,10},{0,1,0,20},{-1,0,0,30}}};
  bool bad_slot=false, bad_owner=false, unreadable=false;
  void begin_frame() noexcept override {}
  bool is_mapped(uptr p,usize n,platform::MemPerms) noexcept override {
    return ((p==narrow_scratch1 || p==narrow_scratch2)&&n<=0x110) ||
      (p==narrow_heap&&n<=sizeof(heap)) || (p==body_data&&n<=sizeof(broad_ids));
  }
  Result<void,platform::MemError> read_bytes(uptr p,std::span<u8> out) noexcept override {
    if (p==body_data && out.size()<=sizeof(broad_ids)) {
      std::memcpy(out.data(),broad_ids.data(),out.size()); return {};
    }
    if (p==narrow_heap && !unreadable && out.size()<=sizeof(heap)) {
      std::memcpy(out.data(),heap.data(),out.size()); return {};
    }
    if (out.size()==sizeof(Mat34) && p==narrow_wrapper+0x80) {
      std::memcpy(out.data(),&matrix,sizeof(matrix)); return {};
    }
    if (out.size()==2 && p==narrow_body+0x8e) {
      store_le<u16>(out.data(),0x1234); return {};
    }
    if (out.size()==4 && p==narrow_body+0x90) {
      store_le<u32>(out.data(),0x89abcdef); return {};
    }
    if (out.size()==8) {
      uptr v=0;
      if (p==narrow_world+0xc00) v=narrow_dispatch;
      else if (p==narrow_body+0xb8) v=bad_owner?0:narrow_wrapper;
      else if (p==narrow_wrapper+0x78) v=narrow_identity;
      else if (p==narrow_identity+8) v=narrow_id;
      else if (p>=body_base+kHssNarrowCollectorVt && p<body_base+kHssNarrowCollectorVt+64) {
        constexpr std::array<u32,8> slots{0x1682864,0x39bc710,0x39bc7a0,0x39bc850,0x19604fc,0x16e9f68,0x3847a0,0x16e9f64};
        v=body_base+slots[(p-body_base-kHssNarrowCollectorVt)/8]+(bad_slot?4:0);
      } else return Err(platform::MemError::Unmapped);
      store_le<uptr>(out.data(),v); return {};
    }
    return Err(platform::MemError::Unmapped);
  }
  Result<void,platform::MemError> write_bytes(uptr,std::span<const u8>) noexcept override {
    assert(false); return Err(platform::MemError::NoPermission);
  }
};
enum class NarrowMock { Inline, Grow, Oversize, BadCount, BadGuard, SkipRelease, BadContext, Alias };
NarrowMock narrow_mock=NarrowMock::Inline;
unsigned narrow_calls=0,narrow_releases=0,narrow_frees=0;
usize narrow_free_size=0;
void mock_narrow_context(void* context) noexcept {
  auto* p=static_cast<u8*>(context);
  store_le<uptr>(p+8,narrow_scratch1);
  store_le<uptr>(p+0x10,narrow_mock==NarrowMock::BadContext?0:narrow_scratch2);
}
void mock_narrow_release(uptr obj) noexcept {
  assert(obj==narrow_scratch1 || obj==narrow_scratch2); ++narrow_releases;
}
void mock_narrow_free(uptr allocator,uptr ptr,usize size) noexcept {
  assert(allocator==body_allocator && ptr==narrow_heap);
  ++narrow_frees; narrow_free_size=size;
}
void mock_narrow_query(void* context,const void* query,const void* source,uptr shape,
                       const void* filter,const void* target,void* ax6,void* ax7) noexcept {
  ++narrow_calls;
  auto* ctx=static_cast<u8*>(context);
  const auto* q=static_cast<const u8*>(query);
  const auto* s=static_cast<const u8*>(source);
  const auto* t=static_cast<const u8*>(target);
  const auto* f=static_cast<const u8*>(filter);
  assert(load_le<uptr>(ctx)==narrow_dispatch && shape==narrow_target);
  assert(load_le<u32>(q+0x14)==4 && load_le<uptr>(q+0x28)==narrow_source);
  assert(load_le<f64>(q+0x40)==-3 && load_le<f64>(q+0x48)==2 && load_le<f64>(q+0x50)==1);
  assert(load_le<f64>(q+0x60)==0 && load_le<f64>(q+0x78)==1);
  assert(load_le<u32>(q+0x80)==0x7f7fffee && load_le<u32>(q+0x8c)==0);
  assert(load_le<uptr>(s)==0 && load_le<uptr>(s+8)==narrow_source &&
      load_le<uptr>(t)==narrow_body && load_le<uptr>(t+8)==narrow_target);
  assert(load_le<u32>(s+0x18)==0xffffffffu && load_le<f32>(t+0x40)==1);
  const auto* sr=reinterpret_cast<const f32*>(load_le<uptr>(s+0x20));
  const auto* tr=reinterpret_cast<const f32*>(load_le<uptr>(t+0x20));
  assert(sr[0]==1 && sr[5]==1 && sr[10]==1 && sr[12]==11 && sr[13]==22 && sr[14]==33 && sr[15]==1);
  assert(tr[0]==0 && tr[2]==-1 && tr[5]==1 && tr[8]==1 && tr[12]==10 && tr[14]==30 && tr[15]==1);
  assert(load_le<u16>(f)==0x1234 && load_le<u32>(f+4)==0x89abcdef && load_le<uptr>(f+8)==narrow_wrapper);
  for (auto* c:{static_cast<u8*>(ax6),static_cast<u8*>(ax7)}) {
    const bool second=c==ax7;
    assert(load_le<uptr>(c)==narrow_vt && load_le<u16>(c+8)==0x40);
    assert(load_le<uptr>(c+0x20)==reinterpret_cast<uptr>(c+0x30) &&
      load_le<u32>(c+0x2c)==0x8000000a && load_le<uptr>(c+0x670)==narrow_world &&
      load_le<u64>(c+0x678)==narrow_id && load_le<u32>(c+0x680)==(second?0x01000001u:1u));
    auto count=second?2:1;
    if ((second || narrow_mock==NarrowMock::Alias) && (narrow_mock==NarrowMock::Grow ||
        narrow_mock==NarrowMock::Oversize || narrow_mock==NarrowMock::Alias)) {
      count=narrow_mock==NarrowMock::Oversize?33:12;
      store_le<uptr>(c+0x20,narrow_heap);
      store_le<u32>(c+0x2c,64);
    } else {
      for (int n=0;n<count;++n) store_le<u32>(c+0x30+n*0xa0+0x68,(second?200u:100u)+unsigned(n));
    }
    store_le<i32>(c+0x28,count);
    store_le<i32>(c+0xc,(second&&narrow_mock==NarrowMock::BadCount)?count+1:count);
    if (second && narrow_mock==NarrowMock::BadGuard) c[0x6a0]=0;
  }
  if (narrow_mock==NarrowMock::SkipRelease) ctx[0x2c]=1;
}
void test_stationary_narrow() {
  using S=HssNarrowStatus;
  NarrowMemory mem;
  const HssOrderedBodyApi body_api{body_world,body_allocator,nullptr,nullptr,
      reinterpret_cast<HssBodyAllocatorFree>(body_base+kHssBodyAllocatorFree)};
  assert(hss_bind_narrow_api(mem,body_base,body_api));
  mem.bad_slot=true; assert(!hss_bind_narrow_api(mem,body_base,body_api));
  mem.bad_slot=false;
  auto target=hss_read_narrow_target(mem,narrow_world,narrow_body,narrow_wrapper,narrow_source,narrow_target);
  assert(target && target->body_id==narrow_id && target->filter16==0x1234);
  mem.bad_owner=true;
  assert(!hss_read_narrow_target(mem,narrow_world,narrow_body,narrow_wrapper,narrow_source,narrow_target));
  mem.bad_owner=false;
  const HssFilterBinding binding{0x6000,0x7000,0x8000,0x9000};
  std::array<u8,0x38> live{};
  store_le<uptr>(live.data(),binding.filter);
  store_le<uptr>(live.data()+8,binding.codec);
  store_le<u32>(live.data()+0x10,0xffff);
  store_le<u32>(live.data()+0x14,1);
  store_le<u32>(live.data()+0x20,0x00fb0001);
  const HssOverlapRequest req{{11,22,33},0.075f,0.2f,1};
  const auto make=[&](const HssNarrowTarget& t) {
    return hss_make_stationary_narrow_inputs(binding,live,binding.bullet,binding.set,req,t);
  };
  auto in=make(*target);
  assert(in);
  assert(!hss_make_stationary_narrow_inputs(binding,live,0,binding.set,req,*target));
  auto bad=*target; bad.matrix.m[0][2]=2;
  assert(!make(bad));
  auto identity=*target; identity.matrix=Mat34{};
  auto id_inputs=make(identity);
  assert(id_inputs && load_le<f64>(id_inputs->query.data()+0x40)==11 &&
      load_le<f64>(id_inputs->query.data()+0x48)==22 && load_le<f64>(id_inputs->query.data()+0x50)==33);
  const HssNarrowApi api{body_allocator,narrow_vt,mock_narrow_context,mock_narrow_release,mock_narrow_query,mock_narrow_free};
  HssNarrowWorkspace scratch{};
  const auto run=[&](NarrowMock mode) {
    narrow_mock=mode;
    const auto r=hss_run_stationary_narrow_into(mem,api,*in,*target,scratch);
    for (u8 v:scratch.context) assert(v==0);
    for (u8 v:scratch.x6.bytes) assert(v==0);
    for (u8 v:scratch.x7.bytes) assert(v==0);
    return r;
  };
  auto r=run(NarrowMock::Inline);
  assert(r.status==S::Complete && r.first.hits().size()==2 && r.second.hits().size()==1 &&
      load_le<u32>(r.first.hits()[0].data()+0x68)==200 && load_le<u32>(r.first.hits()[1].data()+0x68)==201 &&
      load_le<u32>(r.second.hits()[0].data()+0x68)==100 && narrow_releases==2 && narrow_frees==0);
  for (usize i=0;i<mem.heap.size();++i) store_le<u32>(mem.heap[i].data()+0x68,u32(300+i));
  r=run(NarrowMock::Grow);
  assert(r.status==S::Complete && r.first.hits().size()==12 &&
      load_le<u32>(r.first.hits()[11].data()+0x68)==311 && narrow_frees==1 && narrow_free_size==64*0xa0);
  r=run(NarrowMock::Oversize);
  assert(r.status==S::TooMany && r.first.hits().empty() && r.second.hits().empty() && narrow_frees==2);
  mem.unreadable=true; r=run(NarrowMock::Grow);
  assert(r.status==S::Unreadable && r.first.hits().empty() && narrow_frees==3); mem.unreadable=false;
  r=run(NarrowMock::BadCount); assert(r.status==S::InvalidCollector && r.second.hits().empty());
  r=run(NarrowMock::BadGuard); assert(r.status==S::InvalidCollector);
  r=run(NarrowMock::Alias); assert(r.status==S::InvalidCollector && narrow_frees==3);
  auto releases=narrow_releases;
  r=run(NarrowMock::SkipRelease); assert(r.status==S::Complete && narrow_releases==releases);
  const auto calls=narrow_calls;
  r=run(NarrowMock::BadContext); assert(r.status==S::InvalidContext && narrow_calls==calls && narrow_releases==releases+1);
  std::puts("hss stationary narrow: descriptor, rotated targets, native dual collector order, growth and context cleanup passed");
}

struct RouteMemory final:platform::IMemory {
  std::map<uptr,u8> bytes;
  template<class T> void put(uptr p,const T& v) {
    std::array<u8,sizeof(T)> raw{}; std::memcpy(raw.data(),&v,sizeof(T));
    for (usize i=0;i<raw.size();++i) bytes[p+i]=raw[i];
  }
  void begin_frame() noexcept override {}
  bool is_mapped(uptr p,usize n,platform::MemPerms) noexcept override {
    for (usize i=0;i<n;++i) if (!bytes.contains(p+i)) return false;
    return true;
  }
  Result<void,platform::MemError> read_bytes(uptr p,std::span<u8> out) noexcept override {
    if (!is_mapped(p,out.size(),platform::MemPerm::Read)) return Err(platform::MemError::Unmapped);
    for (usize i=0;i<out.size();++i) out[i]=bytes.at(p+i);
    return {};
  }
  Result<void,platform::MemError> write_bytes(uptr,std::span<const u8>) noexcept override {
    assert(false); return Err(platform::MemError::NoPermission);
  }
};
void test_ordered_route_binding() {
  RouteMemory m;
  constexpr uptr base=0x10000000, bullet=0x12000,set=0x13000,wrapper=0x14000,
      handle=0x15000,hvt=0x16000,raw=0x17000,target_owner=0x18000;
  const HssOverlapRequest req{{1,2,3},0.075f,0.2f,1,true};
  m.put(bullet+0xe8,wrapper); m.put(bullet+0xf0,set); m.put(bullet+0xf8,u32{2});
  m.put(wrapper,base+0x4bcbd60);
  m.put(base+0x4bcbd60+0x10,base+0x216e60);
  m.put(base+0x4bcbd60+0x60,base+0x48d1d0);
  m.put(wrapper+0xe0,handle); m.put(handle,hvt); m.put(hvt+0x10,base+0x5836e0);
  m.put(handle+8,raw);
  std::array<u8,0xb0> shape{};
  store_le<uptr>(shape.data(),base+kHssCapsuleVt);
  store_le<u32>(shape.data()+8,0xb0);
  store_le<i32>(shape.data()+0x38,0x48); store_le<u32>(shape.data()+0x3c,2);
  store_le<f32>(shape.data()+0x68,req.radius);
  store_le<Vec3>(shape.data()+0x80,Vec3{0,0,req.length});
  m.put(raw,shape); m.put(wrapper+0x10,1.0f); m.put(wrapper+0xc0,Vec3{0,0,req.length});
  m.put(wrapper+0xcc,Vec3{}); m.put(wrapper+0xd8,req.radius);
  const auto source=hss_read_ordered_source(m,base,bullet,req);
  assert(source && source->shape==raw && source->handle==handle && source->material_verified);
  m.put(bullet+0xf8,u32{3}); assert(!hss_read_ordered_source(m,base,bullet,req));
  m.put(bullet+0xf8,u32{2});
  m.put(wrapper+0x10,2.0f); assert(!hss_read_ordered_source(m,base,bullet,req));
  m.put(wrapper+0x10,1.0f);
  m.put(hvt+0x10,base+0x5836e4); assert(!hss_read_native_shape(m,base,wrapper));
  m.put(hvt+0x10,base+0x5836e0);
  // Newly verified geometry-only wrapper: never call its material decoder.
  constexpr uptr new_vt=base+0x4bcc060, new_get=base+0x3800ef0;
  m.put(wrapper,new_vt); m.put(wrapper+0xe8,handle);
  m.put(new_vt+0x10,base+0x3800c20);
  m.put(new_vt+0x18,base+0x216e50);
  m.put(new_vt+0x20,base+0x37fd1b0);
  m.put(new_vt+0x28,base+0x37fd1c0);
  m.put(new_vt+0x60,new_get);
  m.put(new_get,u32{0xf9400000u | ((0xe8/8)<<10)});
  m.put(new_get+4,u32{0xd65f03c0u});
  const auto geometry=hss_read_native_shape(m,base,wrapper);
  assert(geometry && geometry->shape==raw && !geometry->material_verified);
  const auto never_lookup=+[](uptr,const u32*) noexcept -> uptr {assert(false); return 0;};
  assert(!hss_read_contact_material(m,never_lookup,*geometry,0));
  m.put(new_get+4,u32{0}); assert(!hss_read_native_shape(m,base,wrapper));
  m.put(new_get+4,u32{0xd65f03c0u});
  m.put(new_vt+0x28,base+0x37fd1b0); assert(!hss_read_native_shape(m,base,wrapper));
  m.put(wrapper,base+0x4bcbd60); assert(hss_read_ordered_source(m,base,bullet,req));
  m.put(set+0xc0,u32{3}); m.put(set+0x20,u32{32}); m.put(set+8,u32{0}); m.put(set+0xa0,u32{1});
  const auto route=hss_read_ordered_route(m,bullet,set);
  assert(route && route->sort_mode==3 && route->capacity==32);
  m.put(set+0xc0,u32{2}); assert(!hss_read_ordered_route(m,bullet,set));
  m.put(set+0xc0,u32{0}); m.put(set+0xa0,u32{2}); assert(!hss_read_ordered_route(m,bullet,set));
  m.put(set+0xa0,u32{1}); m.put(set+8,u32{33}); assert(!hss_read_ordered_route(m,bullet,set));
  m.put(target_owner+0x70,u64{0}); m.put(target_owner+0x218,Vec3{}); m.put(target_owner+0x224,Vec3{});
  assert(hss_native_stationary_target(m,target_owner));
  m.put(target_owner+0x224,Vec3{0,0.1f,0}); assert(!hss_native_stationary_target(m,target_owner));
  m.put(target_owner+0x70,u64{0x80}); m.put(target_owner+0xe0,Vec3{}); m.put(target_owner+0xec,Vec3{});
  assert(hss_native_stationary_target(m,target_owner));
  m.put(target_owner+0x70,u64{0xa0}); assert(!hss_native_stationary_target(m,target_owner));
  std::puts("hss route binding: native shape getters, source motion 2, exact capsule, array mode, moving target refusal passed");
}
uptr pipeline_resolve(uptr world,u64 id) noexcept {
  assert(world==narrow_world);
  return id==narrow_id?narrow_body:0;
}
void test_adaptive_aim() {
  using A=HssAimContact; using C=HssAimCadence;
  // Labels (and the normalized enum used by the color switch) never
  // depend on confidence or a disagreement mask.
  for(auto c:{A::Hookable,A::NearHookable,A::SampledHookable}) {
    assert(hss_ordered_aim_nominal(c)==A::Hookable);
    assert(hss_ordered_aim_label(c)=="HSS aim: success");
  }
  for(auto c:{A::Clank,A::NearClank,A::SampledClank}) {
    assert(hss_ordered_aim_nominal(c)==A::Clank);
    assert(hss_ordered_aim_label(c)=="HSS aim: clank");
  }
  for(auto c:{A::Miss,A::Near,A::SampledMiss}) {
    assert(hss_ordered_aim_nominal(c)==A::Miss);
    assert(hss_ordered_aim_label(c)=="HSS aim: miss");
  }
  for(auto c:{A::Unknown,A::Mixed}) {
    assert(hss_ordered_aim_nominal(c)==A::Unknown);
    assert(hss_ordered_aim_label(c)=="HSS aim: unknown");
  }
  assert(hss_aim_without_consensus(A::SampledMiss)==A::Near);
  assert(hss_aim_without_consensus(A::SampledClank)==A::NearClank);
  assert(hss_aim_without_consensus(A::SampledHookable)==A::NearHookable);
  assert(hss_aim_without_consensus(A::Hookable)==A::Hookable);
  assert(hss_aim_without_consensus(A::Unknown)==A::Unknown);
  assert(hss_ordered_aim_confidence_label(A::SampledHookable,0)=="Confidence: 7/7 checks");
  assert(hss_ordered_aim_confidence_label(A::Hookable,0)=="Confidence: strong estimate");
  assert(hss_ordered_aim_confidence_label(A::NearHookable,0)=="Confidence: uncertain");
  assert(hss_ordered_aim_confidence_label(A::NearHookable,5)=="Confidence: mixed nearby checks");
  assert(hss_ordered_aim_confidence_label(A::Unknown,0)=="Confidence: unavailable");

  HssAimMotionTracker motion{};
  Vec3 center{};
  assert(motion.update(center,100)==C::Moving); // initial position has no velocity
  assert(motion.update(center,101)==C::Moving);
  assert(motion.update(center,101)==C::Moving); // repeated frame does not settle
  assert(motion.update(center,102)==C::Moving);
  assert(motion.update(center,103)==C::Steady);
  center.x+=0.001f; assert(motion.update(center,104)==C::Steady);
  center.x+=0.003f; assert(motion.update(center,105)==C::Moving);
  center.x+=0.010f; assert(motion.update(center,106)==C::Fast);
  center.x+=0.003f; assert(motion.update(center,107)==C::Fast);
  center.x+=0.003f; assert(motion.update(center,108)==C::Fast);
  center.x+=0.003f; assert(motion.update(center,109)==C::Moving);
  assert(motion.update(center,110)==C::Moving);
  assert(motion.update(center,111)==C::Moving);
  assert(motion.update(center,112)==C::Steady);
  assert(motion.update(center,150)==C::Moving); // interruption
  motion.reset(); assert(motion.update(center,~0u)==C::Moving);
  center.x+=0.012f; assert(motion.update(center,0)==C::Fast); // frame wrap
  motion.reset();
  assert(motion.update({0,0,0},200)==C::Moving);
  assert(motion.update({0.02f,0,0},201)==C::Fast && motion.lead.len_sq()==0);
  assert(motion.update({0.04f,0,0},202)==C::Fast && dist_sq(motion.lead,{0.02f,0,0})<1e-10f);
  const Vec3 measured{0.04f,0,0},next{0.06f,0,0};
  assert(!hss_aim_spatial_fresh(203,202,next,measured,0.01f,0));
  assert(hss_aim_spatial_fresh(203,202,next,measured+motion.lead,0.01f,0.02f));
  assert(!hss_aim_spatial_fresh(203,202,measured,measured+motion.lead,0.01f,0.02f));
  assert(!hss_aim_spatial_fresh(205,202,next,next,0.01f,0.02f));
  motion.update({0.02f,0,0},203); assert(motion.lead.len_sq()==0); // reversal
  motion.update({0.00f,0,0},204); assert(motion.lead.len_sq()>0);
  motion.update({-0.04f,0,0},206); assert(motion.lead.len_sq()==0); // missed frame
  motion.update({-0.06f,0,0},207); assert(motion.lead.len_sq()==0);
  motion.update({-0.14f,0,0},208); assert(motion.lead.len_sq()==0); // abrupt/oversized
  motion.reset(); assert(motion.lead.len_sq()==0);
  assert(hss_aim_sample_offsets(C::Steady));
  assert(!hss_aim_sample_offsets(C::Moving) && !hss_aim_sample_offsets(C::Fast));

  HssOverlapRequest req{{1,2,3},0.075f,0.2f,100};
  assert(hss_aim_interval(C::Steady)==6 && hss_aim_interval(C::Moving)==3 &&
      hss_aim_interval(C::Fast)==1);
  for(auto cadence:{C::Steady,C::Moving,C::Fast}) {
    req.aim_cadence=cadence;
    const auto interval=hss_aim_interval(cadence);
    assert(!hss_overlap_due(req,100,100-interval+1,~0u,interval));
    assert(hss_overlap_due(req,100,100-interval,~0u,interval));
    assert(!hss_overlap_due(req,100,100,~0u,interval));
    assert(!hss_overlap_due(req,103,90,~0u,interval)); // stale request still refused
    req.verify_stored_point=true;
    assert(hss_overlap_due(req,100,100,~0u,interval)); // actual point unchanged
    assert(!hss_overlap_due(req,101,100,100,interval));
    req.verify_stored_point=false;
  }
  std::puts("hss adaptive aim: fixed labels, confidence fallback, hysteresis, rates, freshness and exact request priority passed");
}

void test_aim_stability() {
  using A=HssAimContact;
  HssAimStability window{};
  HssOverlapRequest q{{1,2,3},0.075f,0.2f,100,false,0.09f};
  const auto probe=[&](A guarded=A::NearHookable,u32 generation=1) {
    return window.prepare(q,0x100,0x200,1,generation,guarded);
  };
  for (u32 i=0;i<6;++i) {
    const auto p=probe(); assert(p);
    if (i==0) assert(dist(*p,q.center+Vec3{0,0.06f,0})<1e-6f);
    window.record(q.frame,A::Hookable);
    if ((i+1)%kHssAimProbesPerTick==0) assert(!probe()); // enforce per-frame cap
    const auto result=window.result();
    assert(result.tested==i+1 && result.matching==i+1);
    assert(!result.boundary_mask(A::NearHookable));
    assert(result.display(A::NearHookable)==(i==5?A::SampledHookable:A::NearHookable));
    if ((i+1)%kHssAimProbesPerTick==0) q.frame+=6;
  }
  // Rolling slot replacement must revoke consensus on disagreement.
  assert(probe()); window.record(q.frame,A::Miss);
  assert(window.result().display(A::NearHookable)==A::NearHookable);
  assert(window.result().miss==1);
  assert(window.result().boundary_mask(A::NearHookable)==(kHssAimMissBit|kHssAimSuccessBit));
  assert(!window.result().boundary_mask(A::NearClank));
  assert(!window.result().boundary_mask(A::Hookable));
  q.frame+=6;
  assert(probe()); window.record(q.frame,A::Unknown);
  assert(window.result().unknown==1 && window.result().matching==4);
  assert(window.result().boundary_mask(A::NearHookable)==5);
  assert(probe()); window.record(q.frame,A::Clank);
  assert(window.result().boundary_mask(A::NearHookable)==7);
  q.frame+=6; q.center.x+=0.01f;
  assert(probe()); assert(window.result().tested==0);
  window.record(q.frame,A::Hookable);
  q.frame+=6; assert(probe(A::NearHookable,2)); assert(window.result().tested==0);
  window.record(q.frame,A::Hookable);
  q.frame+=12; assert(probe(A::NearHookable,2)); assert(window.result().tested==0);
  window.record(q.frame,A::Hookable);
  q.frame+=6; assert(probe(A::Near,2)); assert(window.result().tested==0);
  for (u32 i=0;i<6;++i) {
    assert(probe(A::Near,2)); window.record(q.frame,A::Miss); q.frame+=6;
  }
  assert(window.result().display(A::Near)==A::SampledMiss);
  assert(window.result().display(A::Unknown)==A::Unknown);
  assert(window.result().display(A::NearHookable)==A::NearHookable);
  assert(!probe(A::Clank,2)); assert(!window.valid);
  assert(probe(A::NearClank,2)); window.record(q.frame,A::Clank);
  q.aim_cadence=HssAimCadence::Moving; q.frame+=3;
  assert(!probe(A::NearClank,2)); assert(!window.valid);
  q.aim_cadence=HssAimCadence::Fast; q.frame+=1;
  assert(!probe(A::NearClank,2)); assert(!window.valid);
  q.aim_cadence=HssAimCadence::Steady; q.frame+=6;
  assert(probe(A::NearClank,2)); window.record(q.frame,A::Clank);
  q.verify_stored_point=true; q.frame+=6;
  assert(!probe(A::NearClank,2)); assert(!window.valid);
  std::puts("hss aim stability: six-point rolling consensus, drift, generation, expiry and refusal passed");
}

void test_ordered_pipeline() {
  using S=HssPipelineStatus;
  using A=HssAimContact;
  // Native ties rotate, not stable order and not reversed order.
  for (usize n=1;n<=128;++n) {
    std::array<HssOrderedContact,128> p{};
    for (usize i=0;i<n;++i) {
      p[i].target_key=u32(i);
      p[i].pair_flags=0x800; p[i].entry_flags=1;
    }
    assert(hss_sort_ordered_contacts({p.data(),n},3));
    for (usize i=0;i<n;++i) assert(p[i].target_key==(i+1)%n);
  }
  std::array<HssOrderedContact,4> p{};
  for (auto& pair:p) {pair.pair_flags=0x800; pair.entry_flags=1;}
  p[0].fraction=0.4f; p[1].fraction=-0.2f; p[2].fraction=0.1f; p[3].fraction=0;
  assert(hss_sort_ordered_contacts(p,3));
  assert(p[0].fraction==-0.2f && p[1].fraction==0 && p[2].fraction==0.1f && p[3].fraction==0.4f);
  // Ineligible records are skipped by the iterator; don't treat
  // the native comparator as a total ordering of eligible/excluded.
  p[1].entry_flags=2; p[2].pair_flags=4;
  assert(!hss_ordered_less(p[1],p[0]) && !hss_ordered_less(p[0],p[2]));
  assert(!hss_ordered_contact_eligible(p[1]) && !hss_ordered_contact_eligible(p[2]));
  assert(!hss_sort_ordered_contacts(p,2));
  HssHitBytes hit{};
  store_le<f64>(hit.data()+0x28,0.35);
  const auto projected=hss_project_ordered_contact(hit,1,true,false,0u,0x1100u);
  assert(projected && projected->fraction==0 && projected->separation_known && projected->separation==0.35f);
  assert(projected->pair_flags==0x800 && projected->entry_flags==1);
  assert(hss_project_ordered_contact(hit,1,false,false,0u,0x1100u)->fraction==0.35f);
  store_le<u64>(hit.data()+0x28,0x7ff8000000000000ull);
  assert(!hss_project_ordered_contact(hit,1,false,false,0u,0u));

  // Regression: preserve native ordering, but mark mixed seams and weak
  // penetration uncertain. A first-list signed gap is not a sort priority.
  assert(hss_ordered_aim_uncertainty(0.0f)==0.025f);
  assert(hss_ordered_aim_uncertainty(0.94f)>0.089f);
  assert(hss_ordered_aim_uncertainty(-0.94f)==hss_ordered_aim_uncertainty(0.94f));
  auto confidence=[&](f64 gap, bool mixed, bool hookable, f32 pitch, bool second=false) {
    HssHitBytes raw{};
    store_le<f64>(raw.data()+0x28,gap);
    HssOrderedPipelineResult candidate{};
    candidate.status=S::Complete;
    candidate.selected=hss_project_ordered_contact(raw,1,!second,false,0u,hookable?0x100u:0u);
    assert(candidate.selected);
    candidate.observe(*candidate.selected);
    if (mixed) {
      store_le<f64>(raw.data()+0x28,-0.08);
      candidate.observe(*hss_project_ordered_contact(raw,2,true,false,0u,hookable?0u:0x100u));
    }
    assert(candidate.material_outcome()==(hookable?A::Hookable:A::Clank));
    return hss_ordered_aim_outcome(candidate,HssMissGuard::NotRun,hss_ordered_aim_uncertainty(pitch));
  };
  // The observed seam: hookable selected, ordinary wall also present.
  assert(confidence(-0.001325,true,true,0)==A::NearHookable);
  assert(confidence(-0.018159,false,true,0.935f)==A::NearHookable);
  assert(confidence(-0.013702,false,true,0.844f)==A::NearHookable);
  assert(confidence(-0.140354,false,false,-0.94f)==A::Clank);
  assert(confidence(-0.05,false,true,0)==A::Hookable);
  assert(confidence(-0.003,false,false,0)==A::NearClank);
  assert(confidence(-0.10,true,false,0)==A::NearClank);
  assert(confidence(-0.10,false,true,0,true)==A::NearHookable);
  assert(confidence(-0.10,true,true,0)==A::NearHookable);

  NarrowMemory mem;
  mem.broad_ids[0]=narrow_id; mem.broad_ids[1]=narrow_id;
  HssOrderedBodyApi b{narrow_world,body_allocator,fake_body_query,pipeline_resolve,fake_body_free};
  HssNarrowApi n{body_allocator,narrow_vt,mock_narrow_context,mock_narrow_release,mock_narrow_query,mock_narrow_free};
  const HssFilterBinding binding{0x6000,0x7000,0x8000,0x9000};
  std::array<u8,0x38> live{};
  store_le<uptr>(live.data(),binding.filter); store_le<uptr>(live.data()+8,binding.codec);
  store_le<u32>(live.data()+0x10,0xffff); store_le<u32>(live.data()+0x14,1);
  store_le<u32>(live.data()+0x20,0x00fb0001);
  const HssOverlapRequest req{{11,22,33},0.075f,0.2f,1};
  const HssNativeShapeRef source{0x40000,0x41000,narrow_source,true};
  bool defer_actor=false,missing=false,reject_second=false,reject_first=false;
  unsigned callbacks=0;
  auto read=[&](u64 id,uptr body,uptr wrapper,HssTargetTrace& trace)->std::optional<HssPipelineTarget> {
    ++callbacks;
    if ((callbacks==2 && reject_second) || (callbacks==1 && reject_first)) {
      trace.detail=HssTargetDetail::Shape; return std::nullopt;
    }
    const auto t=hss_read_narrow_target(mem,narrow_world,body,wrapper,narrow_source,narrow_target);
    if (!t || id!=t->body_id) return std::nullopt;
    return HssPipelineTarget{*t,{0x50000,0x51000,narrow_target,true},defer_actor};
  };
  auto material=[&](const HssNativeShapeRef& ref,u32 key)->std::optional<u32> {
    if (ref.shape==narrow_source) return 0x1100u; // source is deliberately hookable
    if (missing && key==201) return std::nullopt;
    return key==201?0x100u:0u;
  };
  HssOrderedWorkspace workspace{};
  for (const auto& slot:workspace.pairs)
    assert(slot.pair_flags==0 && slot.entry_flags==0 && !slot.source_material && !slot.target_material);
  auto run=[&](u32 sort=3,usize cap=128) {
    callbacks=0;
    const auto r=hss_run_ordered_pipeline(mem,b,n,binding,live,req,source,0.05f,sort,cap,workspace,read,material);
    assert(workspace.narrow.result.first.count==0 && workspace.narrow.result.second.count==0);
    for (const auto* list:{&workspace.narrow.result.first,&workspace.narrow.result.second})
      for (const auto& raw:list->records) for (auto v:raw) assert(v==0);
    return r;
  };
  narrow_mock=NarrowMock::Inline;
  fake_native_return={body_data,2,16};
  auto r=run();
  assert(r.status==S::Complete && r.bodies==2 && r.pairs==6 && callbacks==2);
  assert(r.selected && r.selected->target_key==201 && r.material_outcome()==A::Hookable);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::NotRun)==A::Hookable);
  assert(hss_ordered_aim_outcome({},HssMissGuard::Clear)==A::Unknown);
  r=run(0); assert(r.status==S::Complete && r.selected->target_key==200 && r.material_outcome()==A::Clank);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::NotRun)==A::Clank);
  missing=true; r=run(); assert(r.status==S::Complete && r.material_outcome()==A::Unknown); missing=false;
  defer_actor=true; r=run(); assert(r.material_outcome()==A::Unknown); defer_actor=false;
  reject_second=true; r=run(); assert(r.status==S::TargetRejected && r.pairs==3 && !r.selected && r.material_outcome()==A::Unknown); reject_second=false;
  reject_first=true; r=run();
  assert(r.status==S::TargetRejected && r.pairs==3 && callbacks==2 &&
      r.rejected_count==1 && r.rejected_body==narrow_id && r.trace_count==2 &&
      r.traces[0].detail==HssTargetDetail::Shape &&
      r.traces[1].detail==HssTargetDetail::Complete &&
      r.traces[1].first+r.traces[1].second==3 &&
      !r.selected && r.material_outcome()==A::Unknown);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::Clear)==A::Unknown);
  reject_first=false;
  r=run(3,2); assert(r.status==S::PairLimit && !r.selected && r.material_outcome()==A::Unknown);
  r=run(1); assert(r.status==S::Incompatible && callbacks==0);
  narrow_mock=NarrowMock::BadCount;
  r=run(); assert(r.status==S::NarrowFailed && !r.selected && r.material_outcome()==A::Unknown);
  fake_native_return={}; r=run(); assert(r.status==S::Complete && r.bodies==0 && r.material_outcome()==A::Miss);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::Clear)==A::Miss);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::NearSurface)==A::Near);
  assert(hss_ordered_aim_outcome(r,HssMissGuard::NotRun)==A::Unknown);
  fake_native_return={body_data,129,256}; r=run(); assert(r.status==S::BodyQueryFailed && r.material_outcome()==A::Unknown);
  // Reuse after failure; no stale selected pair.
  narrow_mock=NarrowMock::Inline; fake_native_return={body_data,1,16};
  r=run(); assert(r.status==S::Complete && r.pairs==3 && r.selected && r.selected->target_key==201);
  const platform::Region stack{0x100000,0x20000,platform::MemPerm::ReadWrite,0xb};
  assert(hss_query_stack_headroom(stack,0x110000)==kHssStackReserve);
  assert(!hss_query_stack_headroom(stack,0x120000));
  assert(!hss_query_stack_headroom(stack,0xfffff));
  auto other=stack; other.type=5; assert(!hss_query_stack_headroom(other,0x110000));
  auto ro=stack; ro.perm=platform::MemPerm::Read; assert(!hss_query_stack_headroom(ro,0x110000));
  std::puts("hss ordered pipeline: dual list/body order, tie and fraction sorting, winning material, actor deferral, all-or-nothing failures passed");
}

constexpr uptr base = 0x10000000;
struct Memory final : platform::IMemory {
  std::array<uptr, 2> fn{};
  bool corrupt = false;
  static constexpr uptr world = 0x555000, world_vt = 0x666000;
  void begin_frame() noexcept override {}
  bool is_mapped(uptr addr, usize n, platform::MemPerms) noexcept override {
    if (n == 8 && (addr == base + kBuilds[0].phive_mgr_ptr ||
        addr == 0x1000 || addr == 0x2000 + 0xc0 || addr == 0x3000 + 0xc8 ||
        addr == 0x4000 + 0xe0 || addr == world || addr == world_vt + 0x460)) return true;
    for (usize i = 0; i < 2; ++i)
      if ((addr == base + kHssNativeSlots[i] && n == 8) ||
          (addr == base + kHssNativeSites[i] && n == 4) ||
          (addr == base + kHssNativeSites[i] - 4 && n == 4)) return true;
    return false;
  }
  Result<void, platform::MemError> read_bytes(uptr addr, std::span<u8> out) noexcept override {
    if (out.size() == 8) {
      uptr ptr = 0;
      if (addr == base + kBuilds[0].phive_mgr_ptr) ptr = 0x1000;
      else if (addr == 0x1000) ptr = 0x2000;
      else if (addr == 0x2000 + 0xc0) ptr = 0x3000;
      else if (addr == 0x3000 + 0xc8) ptr = 0x4000;
      else if (addr == 0x4000 + 0xe0) ptr = world;
      else if (addr == world) ptr = world_vt;
      else if (addr == world_vt + 0x460) ptr = base + 0x1890668;
      if (ptr) { std::memcpy(out.data(), &ptr, 8); return {}; }
    }
    for (usize i = 0; i < 2; ++i) {
      if (addr == base + kHssNativeSlots[i] && out.size() == 8) {
        std::memcpy(out.data(), &fn[i], 8);
        return {};
      }
      if (out.size() != 4) continue;
      u32 value = 0;
      if (addr == base + kHssNativeSites[i] - 4) value = kHssNativePrevInsn[i];
      else if (addr == base + kHssNativeSites[i]) {
        const u32 at = kBuilds[0].cave_start + kHssNativeOffsets[i];
        value = 0x14000000u | (((at - kHssNativeSites[i]) >> 2) & 0x3FFFFFFu);
        if (corrupt && i == 1) value = 0;
      } else continue;
      std::memcpy(out.data(), &value, 4);
      return {};
    }
    return Err(platform::MemError::Unmapped);
  }
  Result<void, platform::MemError> write_bytes(uptr addr, std::span<const u8> in) noexcept override {
    for (usize i = 0; i < 2; ++i)
      if (addr == base + kHssNativeSlots[i] && in.size() == 8) {
        std::memcpy(&fn[i], in.data(), 8);
        return {};
      }
    return Err(platform::MemError::Unmapped);
  }
};
unsigned captured = 0, raw = 0;
bool saw_dropped = false, ready = false, rejected = false;
bool geometry = false, exact_caller = false, endpoints = false, repeated = false, raw_values = false, world_hit = false, world_all = false;
void printed(std::string_view s) noexcept {
  if (s.starts_with("HSS native: geometry weapon=") || s.starts_with("HSS world: closest RESULT")) ++captured;
  if (s.starts_with("HSS native: raw hit list=")) {
    ++raw;
    if (s.find("pos 4.000000 5.000000 6.000000 distance=0.125000 normal 0.000000 1.000000 0.000000 keys=000000ab/000000cd") != s.npos)
      raw_values = true;
  }
  if (s.starts_with("HSS world: hit index=0 pos 1.000000 2.000000 3.000000 distance=-0.125000")) world_hit = true;
  if (s.starts_with("HSS world: closest RESULT") && s.find("collector_off=4bed590") != s.npos && s.find("count=2 status=1 capacity=2 copied=2") != s.npos) world_all = true;
  if (s.find("counts=1/0 copied=1/0") != s.npos) geometry = true;
  if (s.find("collector_off=4bed5e0") != s.npos) exact_caller = true;
  if (s.find("geometry endpoints 1.000000 2.000000 3.000000 / 1.000000 2.000000 3.000000") != s.npos) endpoints = true;
  if (s.find("dropped=2 ") != s.npos) saw_dropped = true;
  if (s.find("repeated=24 ") != s.npos) repeated = true;
  if (s.find("geometry and world closest-points result observers ready") != s.npos) ready = true;
  if (s.find("verification failed") != s.npos) rejected = true;
}
}
int main() {
  test_private_overlap();
  test_ordered_body_query();
  test_stationary_narrow();
  test_ordered_route_binding();
  test_adaptive_aim();
  test_aim_stability();
  test_ordered_pipeline();
  Memory mem;
  const GameEnv env{&mem, base, &kBuilds[0]};
  test::fake_log().printed = &printed;
  // Incompatible second site => both slots remain off.
  mem.corrupt = true;
  init_hss_predictor(env);
  hss_predictor_watch(env, 0x111000, 0x222000, 1);
  assert(rejected && !mem.fn[0] && !mem.fn[1]);
  mem.corrupt = false;
  init_hss_predictor(env);
  assert(ready);
  hss_predictor_watch(env, 0x111000, 0x222000, 2);
  assert(mem.fn[0] && mem.fn[1]);
  const auto query = reinterpret_cast<void(*)(uptr,uptr) noexcept>(mem.fn[0]);
  const auto closest = reinterpret_cast<void(*)(uptr,uptr,uptr) noexcept>(mem.fn[1]);
  std::array<u32, 16> world_query{}, transform{};
  alignas(16) std::array<u8, 0xd8> collector{};
  alignas(16) std::array<u8, 0xb30> world_frame{};
  const uptr q = reinterpret_cast<uptr>(world_query.data());
  const uptr wsp = reinterpret_cast<uptr>(world_frame.data());
  std::memcpy(world_frame.data() + 0x50, &q, 8);
  std::memcpy(world_frame.data() + 0xac0, transform.data(), sizeof(transform));
  auto set_collector = [&](usize off, auto value) { std::memcpy(collector.data() + off, &value, sizeof(value)); };
  set_collector(0, uptr{base + 0x4bed5e0});
  set_collector(0xc, u32{1});
  set_collector(0x20+0x10, std::array<double,4>{1, 2, 3, -0.125});
  auto observe = [&](uptr world) { closest(wsp, world, reinterpret_cast<uptr>(collector.data())); };
  alignas(16) std::array<u8, 0x1150> frame{};
  std::array<uptr, 8> narrow{};
  alignas(16) std::array<u8, 0xa0> hit{};
  const uptr a = reinterpret_cast<uptr>(narrow.data());
  const uptr sp = reinterpret_cast<uptr>(frame.data());
  auto set_frame = [&](usize offset, auto value) {
    std::memcpy(frame.data() + offset, &value, sizeof(value));
  };
  set_frame(0x90, a);
  narrow[1] = 0x333000; // unrelated contact set
  query(sp, 0x456000);
  observe(0x333000);
  hss_predictor_watch(env, 0x111000, 0x222000, 3);
  assert(captured == 0);
  narrow[1] = 0x222000;
  std::array<f32, 3> start{1, 2, 3}, end{1, 2, 3};
  narrow[4] = reinterpret_cast<uptr>(start.data());
  narrow[5] = reinterpret_cast<uptr>(end.data());
  auto set_hit = [&](usize offset, auto value) {
    std::memcpy(hit.data() + offset, &value, sizeof(value));
  };
  set_hit(0, std::array<f32, 3>{0, 1, 0});
  set_hit(0x10, std::array<double, 4>{4, 5, 6, 0.125});
  set_hit(0x40, u32{0xab});
  set_hit(0x68, u32{0xcd});
  set_frame(0x8ec, i32{1});
  set_frame(0x900, reinterpret_cast<uptr>(hit.data()));
  // Quiet by default: real observer callbacks still run and remain armed,
  // but passive samples are not queued. Flood the callback without draining;
  // the first verbose sample must still fit in the queue.
  for (int i = 0; i < 30; ++i) query(sp, 0x456000);
  assert(captured == 0 && raw == 0 && mem.fn[0] && mem.fn[1]);
  hss_predictor_set_diagnostic_logging(true);
  query(sp, 0x456000);
  set_collector(0, uptr{0x777000});
  observe(Memory::world); // unrecognized collector
  set_collector(0, uptr{base + 0x4bed5e0});
  observe(Memory::world);
  observe(Memory::world); // rate limit
  hss_predictor_watch(env, 0x111000, 0x222000, 4);
  assert(captured == 2 && raw == 1 && geometry && raw_values && exact_caller && endpoints && world_hit);
  // Repeated identical native hits are suppressed, and queue remains bounded.
  for (int i = 0; i < 26; ++i) query(sp, 0x456000);
  hss_predictor_watch(env, 0x111000, 0x222000, 65);
  assert(captured == 2 && raw == 1 && saw_dropped && repeated);
  // A different target and empty collectors must still be observed.
  set_frame(0x8ec, i32{0});
  query(sp, 0x789000);
  hss_predictor_watch(env, 0x111000, 0x222000, 65);
  assert(captured == 3 && raw == 1);
  alignas(16) std::array<u8, 0x140> records{};
  set_collector(0, uptr{base + 0x4bed590});
  set_collector(0xc0, reinterpret_cast<uptr>(records.data()));
  set_collector(0xc8, u32{2});
  set_collector(0xcc, u32{0x80000002});
  observe(Memory::world);
  hss_predictor_watch(env, 0x111000, 0x222000, 66);
  assert(captured == 4 && world_all);
  hss_predictor_set_diagnostic_logging(false);
  query(sp, 0xabc000);
  hss_predictor_watch(env, 0x111000, 0x222000, 67);
  assert(captured == 4 && mem.fn[0] && mem.fn[1]);
  hss_predictor_watch(env, 0, 0, 67);
  assert(!mem.fn[0] && !mem.fn[1]);
  observe(Memory::world); // callback in flight when disabled
  hss_predictor_watch(env, 0, 0, 68);
  assert(captured == 4);
  test::fake_log().printed = nullptr;
  std::puts("hss native diagnostic: quiet/verbose observers, geometry, world query, filtering, deduplication, bounded queue, disarm passed");
}
