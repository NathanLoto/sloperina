#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <type_traits>
#include <utility>

namespace gz {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using f32 = float;
using f64 = double;
using usize = std::size_t;
using isize = std::ptrdiff_t;
using uptr = std::uintptr_t;

template <typename T, typename E>
using Result = std::expected<T, E>;

template <typename E>
constexpr auto Err(E&& err) {
  return std::unexpected<std::decay_t<E>>(std::forward<E>(err));
}

template <typename T, typename E>
constexpr std::optional<T> to_optional(Result<T, E>&& r) noexcept {
  return r.has_value() ? std::optional<T>(std::move(*r)) : std::nullopt;
}

struct NonCopyable {
  constexpr NonCopyable() = default;
  NonCopyable(const NonCopyable&) = delete;
  NonCopyable& operator=(const NonCopyable&) = delete;
  NonCopyable(NonCopyable&&) = delete;
  NonCopyable& operator=(NonCopyable&&) = delete;
};

template <typename... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};

// Frames in a second, for timeouts written in seconds. The frame hook runs once per game frame
// (the game's frame counter, main+frame_counter, advances once per hook call).
inline constexpr u32 kGameFps = 60;

}  // namespace gz

// A function kept as one out-of-line copy in the module: never inlined into a caller or specialised
// for one. For helpers large enough that a copy per call site, or per unit, costs code size.
#if defined(__GNUC__) && !defined(__clang__)
#define GZ_OUTLINE [[gnu::noinline, gnu::noipa]]
#else
#define GZ_OUTLINE [[gnu::noinline]]
#endif

#define GZ_TRY(var, expr)                  \
  auto _gz_res_##var = (expr);             \
  if (!_gz_res_##var.has_value())          \
    return ::gz::Err(_gz_res_##var.error()); \
  auto var = std::move(*_gz_res_##var)

// Returns the error of a Result<void, E> expression, if it holds one.
#define GZ_TRY_VOID(expr)                    \
  do {                                       \
    auto _gz_res = (expr);                   \
    if (!_gz_res.has_value())                \
      return ::gz::Err(_gz_res.error());     \
  } while (0)
