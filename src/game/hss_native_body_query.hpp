#pragma once

#include <limits>
#include "game/hss_native_broadphase.hpp"
#include "platform/memory.hpp"

namespace gz::game {

// The exact array ABI used by the stationary dispatcher at 0x39CD8CC.
// The high capacity bit means non-owned storage; the initial state is
// an empty non-owned array. The game alone allocates its output buffer.
struct HssNativeBodyArray {
  uptr data=0;
  i32 size=0;
  u32 capacity_flags=0x80000000u;
};
static_assert(sizeof(HssNativeBodyArray)==0x10 &&
    offsetof(HssNativeBodyArray,size)==8 &&
    offsetof(HssNativeBodyArray,capacity_flags)==0xc);

inline constexpr u32 kHssBodyAllocatorGlobal=0x4c322a0;
inline constexpr u32 kHssBodyAllocatorFree=0x1637694;
inline constexpr u32 kHssCapsuleConfigGlobal=0x4c18258;
using HssWorldBodyQuery=void(*)(uptr,const void*,HssNativeBodyArray*) noexcept;
using HssWorldBodyResolve=uptr(*)(uptr,u64) noexcept;
using HssBodyAllocatorFree=void(*)(uptr,uptr,usize) noexcept;

struct HssOrderedBodyApi {
  uptr world=0, allocator=0;
  HssWorldBodyQuery query=nullptr;
  HssWorldBodyResolve resolve=nullptr;
  HssBodyAllocatorFree free=nullptr;
};

// Call only in the locked world of a verified 1.0.0 executable; all
// pointers are read afresh. Never cache the allocator or world pointers.
inline std::optional<HssOrderedBodyApi> hss_bind_ordered_body_api(
    platform::IMemory& mem, uptr base, uptr world) noexcept {
  const auto read_ptr=[&](uptr p)->uptr {
    const auto value=mem.read_ptr(p);
    return value.has_value()?value.value():0;
  };
  if (!base || !world) return std::nullopt;
  const uptr vt=read_ptr(world);
  const uptr allocator=read_ptr(base+kHssBodyAllocatorGlobal);
  const uptr allocator_vt=allocator?read_ptr(allocator):0;
  if (!vt || !allocator_vt ||
      read_ptr(vt+0x410)!=base+kHssWorldBodyQuery ||
      read_ptr(vt+0x118)!=base+kHssWorldBodyResolve ||
      read_ptr(allocator_vt+0x20)!=base+kHssBodyAllocatorFree)
    return std::nullopt;
  return HssOrderedBodyApi{world,allocator,
      reinterpret_cast<HssWorldBodyQuery>(base+kHssWorldBodyQuery),
      reinterpret_cast<HssWorldBodyResolve>(base+kHssWorldBodyResolve),
      reinterpret_cast<HssBodyAllocatorFree>(base+kHssBodyAllocatorFree)};
}

// Mirror the native config lookup, distinguishing unreadable pointers
// from genuinely null manager/config (the only default-radius branches).
inline std::optional<f32> hss_read_capsule_minimum(
    platform::IMemory& mem,uptr base) noexcept {
  if (!base) return std::nullopt;
  const auto holder=mem.read_ptr(base+kHssCapsuleConfigGlobal);
  if (!holder.has_value() || !holder.value()) return std::nullopt;
  const auto manager=mem.read_ptr(holder.value());
  if (!manager.has_value()) return std::nullopt;
  if (!manager.value()) return 0.05f;
  const auto config=mem.read_ptr(manager.value()+0xc0);
  if (!config.has_value()) return std::nullopt;
  if (!config.value()) return 0.05f;
  const auto radius=mem.read<f32>(config.value()+0x22c);
  if (!radius.has_value() || !(radius.value()>=0 && radius.value()<=1))
    return std::nullopt;
  return radius.value();
}

inline constexpr usize kHssOrderedBodyLimit=128;
enum class HssBodyQueryStatus : u8 {
  Incompatible, Complete, TooMany, CorruptArray, Unreadable
};
struct HssOrderedBodyResult {
  HssBodyQueryStatus status=HssBodyQueryStatus::Incompatible;
  u32 count=0;
  std::array<u64,kHssOrderedBodyLimit> ids{};
  // Incomplete lists MUST NOT feed per-target selection.
  std::span<const u64> ordered_ids() const noexcept {
    return status==HssBodyQueryStatus::Complete && count<=ids.size()?
        std::span<const u64>{ids.data(),count}:std::span<const u64>{};
  }
  bool faulted() const noexcept {
    return status==HssBodyQueryStatus::CorruptArray ||
        status==HssBodyQueryStatus::Unreadable;
  }
};

// Native query/cleanup ABI, NOT invoked by the current gameplay hooks.
// Use while holding the same native world lock, with a verified API
// and descriptor. No live contact set is modified. Copy the complete
// list before freeing it; preserve full 64-bit IDs, order, duplicates.
// On malformed ownership or unreadable allocation, fail closed and do
// not try to free an untrusted pointer. Caller must disable this probe
// for the session on faulted() (even if a valid array was reclaimed).
inline HssOrderedBodyResult hss_run_ordered_body_query(
    platform::IMemory& mem,const HssOrderedBodyApi& api,
    const std::array<u8,0x50>& query) noexcept {
  HssOrderedBodyResult result{};
  if (!api.world || !api.allocator || !api.query || !api.resolve || !api.free)
    return result;
  alignas(16) auto private_query=query;
  HssNativeBodyArray native{};
  api.query(api.world,private_query.data(),&native);
  const u32 capacity=native.capacity_flags&0x7fffffffu;
  const bool owned=(native.capacity_flags&0x80000000u)==0;
  if (!native.data) {
    result.status=(native.size==0 && capacity==0)?
        HssBodyQueryStatus::Complete:HssBodyQueryStatus::CorruptArray;
    return result;
  }
  // The array began with no backing storage; a non-owned returned
  // pointer is not part of this ABI. Sanity-limit claims before
  // asking SafeMem about the returned capacity.
  constexpr usize kMaxAllocationIds=1u<<20;
  const usize bytes=usize(capacity)*sizeof(u64);
  if (!owned || !capacity || capacity>kMaxAllocationIds ||
      native.data<0x1000u || (native.data&7u) ||
      native.data>std::numeric_limits<uptr>::max()-bytes ||
      !mem.is_mapped(native.data,bytes,platform::MemPerm::Read)) {
    result.status=HssBodyQueryStatus::CorruptArray;
    return result;
  }
  // Match the dispatcher's cleanup ABI exactly (capacity, not count).
  if (native.size<0 || u32(native.size)>capacity) {
    result.status=HssBodyQueryStatus::CorruptArray;
  } else {
    result.count=u32(native.size);
    if (result.count>kHssOrderedBodyLimit) {
      result.status=HssBodyQueryStatus::TooMany;
    } else if (result.count && !mem.read_bytes(native.data,
        bytes_of(result.ids.data(),usize(result.count)*sizeof(u64))).has_value()) {
      result.status=HssBodyQueryStatus::Unreadable;
    } else result.status=HssBodyQueryStatus::Complete;
  }
  native.size=0;
  api.free(api.allocator,native.data,bytes);
  return result;
}

enum class HssBodyVisitStatus : u8 { Incomplete, Complete, InvalidTarget, VisitorRejected };

// Keep the native resolver and each target wrapper inside the locked
// call scope. No target pointer is returned in HssOrderedBodyResult.
// A visit that fails partway is incomplete: discard any partial narrow
// results. The resolver expects IDs from this exact world and query.
template<typename Visitor>
HssBodyVisitStatus hss_visit_ordered_bodies(
    platform::IMemory& mem,const HssOrderedBodyApi& api,
    const HssOrderedBodyResult& result,Visitor&& visit) noexcept {
  if (!api.world || !api.resolve ||
      result.status!=HssBodyQueryStatus::Complete || result.count>result.ids.size())
    return HssBodyVisitStatus::Incomplete;
  for (const u64 id:result.ordered_ids()) {
    const uptr body=api.resolve(api.world,id);
    if (body<0x1000u || (body&7u) || body>std::numeric_limits<uptr>::max()-0xb8u)
      return HssBodyVisitStatus::InvalidTarget;
    const auto wrapper=mem.read_ptr(body+0xb8u);
    if (!wrapper.has_value() || wrapper.value()<0x1000u || (wrapper.value()&7u))
      return HssBodyVisitStatus::InvalidTarget;
    if (!visit(id,body,wrapper.value())) return HssBodyVisitStatus::VisitorRejected;
  }
  return HssBodyVisitStatus::Complete;
}

}  // namespace gz::game
