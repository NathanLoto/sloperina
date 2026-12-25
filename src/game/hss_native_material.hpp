#pragma once

#include "core/types.hpp"

namespace gz::game {

// Game 1.0.0, build 33FA6C2C...: main+0x2FE09D0 loads byte +0xD
// in a 16-byte native contact material, tests mask 0x11 and returns bool.
// On little-endian AArch64 this is exactly mask 0x1100 on word +0xC.
// It is the game's *material* predicate, not the entire hit decision:
// actor-specific logic can also allow a pull without these bits.
constexpr bool hss_native_material_hookable(u32 material_word_c) noexcept {
  return (material_word_c & 0x1100u) != 0;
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
