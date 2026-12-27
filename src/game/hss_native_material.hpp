#pragma once

#include <array>

#include "core/types.hpp"
#include "platform/memory.hpp"

namespace gz::game {

// Game 1.0.0, build 33FA6C2C...: main+0x2FE09D0 loads byte +0xD
// in a 16-byte native contact material, tests mask 0x11 and returns bool.
// On little-endian AArch64 this is exactly mask 0x1100 on word +0xC.
// It is the game's *material* predicate, not the entire hit decision:
// actor-specific logic can also allow a pull without these bits.
constexpr bool hss_native_material_hookable(u32 material_word_c) noexcept {
  return (material_word_c & 0x1100u) != 0;
}

// Water material 28 (see COLLISION.md). A Water-material triangle
// alone is NOT a water volume: require the observed type-11 wrapper,
// actorless body flags and exact default material record. The material
// getter is a checked load of shape_wrapper+8, not a native shape call.
// This narrow exception was observed in Kakariko and Water Temple.
inline constexpr u32 kHssWaterShapeVt=0x4bcca38;
constexpr bool hss_water_material(const std::array<u32,4>& words) noexcept {
  return words==std::array<u32,4>{28,0,0,0};
}
enum class HssWaterVolume : u8 { NotCandidate, Unverified, OtherMaterial, Verified };
inline HssWaterVolume hss_read_water_volume(platform::IMemory& mem,uptr base,
    uptr body_wrapper,uptr expected_shape=0) noexcept {
  if (!base || !body_wrapper) return HssWaterVolume::NotCandidate;
  const auto ptr=[&](uptr p) {return mem.read_ptr(p).value_or(0);};
  const uptr shape=ptr(body_wrapper+0x28);
  if (!shape || (expected_shape && shape!=expected_shape) ||
      ptr(shape)!=base+kHssWaterShapeVt) return HssWaterVolume::NotCandidate;
  const auto flags=mem.read<u32>(body_wrapper+0x70);
  const auto holder=mem.read_ptr(body_wrapper+0x108);
  if (!flags.has_value() || flags.value()!=0x440u || !holder.has_value())
    return HssWaterVolume::Unverified;
  if (holder.value()) {
    const auto actor=mem.read_ptr(holder.value()+8);
    if (!actor.has_value() || actor.value()) return HssWaterVolume::Unverified;
  }
  const uptr vt=base+kHssWaterShapeVt;
  if (ptr(vt+0x10)!=base+0x3807a50 || ptr(vt+0x18)!=base+0x216e50 ||
      mem.read<u32>(base+0x3807a50).value_or(0)!=0x52800160u ||
      mem.read<u32>(base+0x3807a54).value_or(0)!=0xd65f03c0u ||
      mem.read<u32>(base+0x216e50).value_or(0)!=0xf9400400u ||
      mem.read<u32>(base+0x216e54).value_or(0)!=0xd65f03c0u)
    return HssWaterVolume::Unverified;
  const uptr record=ptr(shape+8);
  if (!record) return HssWaterVolume::Unverified;
  const auto words=mem.read<std::array<u32,4>>(record);
  if (!words.has_value()) return HssWaterVolume::Unverified;
  if (!hss_water_material(words.value())) return HssWaterVolume::OtherMaterial;
  // Don't publish a classification if the borrowed body changed shape.
  if (ptr(body_wrapper+0x28)!=shape || ptr(shape)!=vt || ptr(shape+8)!=record ||
      mem.read_ptr(body_wrapper+0x108).value_or(~uptr{0})!=holder.value())
    return HssWaterVolume::Unverified;
  return HssWaterVolume::Verified;
}

// Native contact iterator at main+0x6CE310, array/linked paths.
// These are properties of a real, processed pair. They must NOT be
// applied to raw private-world collector records (different ABI).
constexpr bool hss_native_pair_eligible(u8 entry_flags, u16 pair_flags) noexcept {
  return !(entry_flags & 2u) && !(pair_flags & 4u);
}

// Native result builder main+0x2FEEA00 selects pair material side
// using entry+8 bit 0. This returns the start of the 16-byte record,
// not the predicate word itself.
constexpr u32 hss_native_pair_material_offset(u8 entry_flags) noexcept {
  return (entry_flags & 1u) ? 0x38u : 0x28u;
}

}  // namespace gz::game
