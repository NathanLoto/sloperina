#pragma once

#include <array>

#include "core/types.hpp"
#include "platform/buttons.hpp"
#include "platform/nn_sdk.hpp"

namespace gz::platform {

enum class ControllerKind : u8 {
  Pro = 0,
  JoyCons = 1,
  Handheld = 2,
};

struct StickState {
  i32 lx = 0;
  i32 ly = 0;
  i32 rx = 0;
  i32 ry = 0;
};

struct StickOverride {
  bool left = false;
  bool right = false;
  StickState values{};
};

// Layered game-input arbitration applied inside the nn::hid::GetNpadStates hook.
// Precedence:
//   1. block_game / hold_game / freecam_game -> zeros sticks and sets buttons = title_buttons.
//   2. force_active (frame-advance input buffering) -> ORs buttons & overrides active sticks.
//   3. hide_from_game (context-masked binds, e.g. L while levitating) -> clears masked bits.
//   4. remote_active (remote script / automated test injection) -> applied AFTER hide_from_game.
//   4b. hide_from_all (buttons a feature takes over, such as its wheel's) -> clears masked bits, a
//      remote script's too, so a script pressing them does as the pad does.
//   5. test_buttons (a feature's own presses, such as the cucco test's) -> ORed after remote.
//   6. title_buttons -> ORed last (allows backing out of game menus while blocked).
struct InputArbitrator {
  bool block_game = false;
  bool hold_game = false;
  bool freecam_game = false;
  u32 hide_from_game = 0;
  u32 hide_from_all = 0;

  bool force_active = false;
  u32 force_buttons = 0;
  StickOverride force_sticks{};

  bool remote_active = false;
  u32 remote_buttons = 0;
  StickOverride remote_sticks{};

  u32 test_buttons = 0;
  u32 title_buttons = 0;

  constexpr bool any_active() const noexcept {
    return block_game || hold_game || freecam_game || hide_from_game != 0 || hide_from_all != 0 || force_active ||
           remote_active || test_buttons != 0 || title_buttons != 0;
  }

  constexpr void clear_force() noexcept {
    force_active = false;
    force_buttons = 0;
    force_sticks = {};
  }

  constexpr void clear_remote() noexcept {
    remote_active = false;
    remote_buttons = 0;
    remote_sticks = {};
  }
};

// ORs `buttons` into the state and overrides each stick the overlay drives.
template <typename Sticks>
constexpr void apply_overlay(nn::hid::NpadFullKeyState& st, u32 buttons,
                             const Sticks& sticks) noexcept {
  st.buttons |= buttons;
  if (sticks.left) {
    st.lx = sticks.values.lx;
    st.ly = sticks.values.ly;
  }
  if (sticks.right) {
    st.rx = sticks.values.rx;
    st.ry = sticks.values.ry;
  }
}

// Pure state-filtering function shared by NpadInput::filter_game_states and host unit tests.
inline void filter_npad_states(const InputArbitrator& arb, void* states, int count) noexcept {
  if (!arb.any_active() || !states || count <= 0)
    return;
  constexpr usize kStride = 0x28;
  for (int i = 0; i < count; ++i) {
    auto* st = reinterpret_cast<nn::hid::NpadFullKeyState*>(static_cast<u8*>(states) +
                                                            static_cast<usize>(i) * kStride);
    if (arb.block_game || arb.hold_game || arb.freecam_game) {
      st->buttons = arb.title_buttons;
      st->lx = st->ly = st->rx = st->ry = 0;
      continue;
    }
    if (arb.force_active)
      apply_overlay(*st, arb.force_buttons, arb.force_sticks);
    st->buttons &= ~static_cast<u64>(arb.hide_from_game);
    if (arb.remote_active)
      apply_overlay(*st, arb.remote_buttons, arb.remote_sticks);
    st->buttons &= ~static_cast<u64>(arb.hide_from_all);
    st->buttons |= arb.test_buttons | arb.title_buttons;
  }
}

class IInput {
 protected:
  ~IInput() = default;

 public:
  virtual void update() noexcept = 0;
  virtual u32 held() const noexcept = 0;
  virtual u32 pressed() const noexcept = 0;
  virtual u32 released() const noexcept = 0;
  virtual u32 fired() const noexcept = 0;
  virtual StickState sticks() const noexcept = 0;
  virtual ControllerKind controller() const noexcept = 0;
  virtual InputArbitrator& arbitrator() noexcept = 0;
  virtual const InputArbitrator& arbitrator() const noexcept = 0;
};

// The sticks, with the ones a remote script drives in its values.
inline StickState sticks_with_remote(const IInput& inp) noexcept {
  StickState st = inp.sticks();
  const auto& arb = inp.arbitrator();
  if (arb.remote_active && arb.remote_sticks.left) {
    st.lx = arb.remote_sticks.values.lx;
    st.ly = arb.remote_sticks.values.ly;
  }
  if (arb.remote_active && arb.remote_sticks.right) {
    st.rx = arb.remote_sticks.values.rx;
    st.ry = arb.remote_sticks.values.ry;
  }
  return st;
}

// The held buttons, and those a remote script holds.
inline u32 held_with_remote(const IInput& inp) noexcept {
  const auto& arb = inp.arbitrator();
  return inp.held() | (arb.remote_active ? arb.remote_buttons : 0u);
}

// Match the game's effective held-button state, including buffered and
// remote inputs and menu/camera masking, without modifying the arbitrator.
inline u32 effective_game_buttons(const IInput& inp) noexcept {
  nn::hid::NpadFullKeyState state{};
  state.buttons=inp.held();
  filter_npad_states(inp.arbitrator(),&state,1);
  return static_cast<u32>(state.buttons);
}

class NpadInput final : public IInput {
 public:
  constexpr NpadInput() noexcept = default;

  const char* hook_game(uptr main_base) noexcept;

  void update() noexcept override;
  u32 held() const noexcept override { return held_; }
  u32 pressed() const noexcept override { return pressed_; }
  u32 released() const noexcept override { return released_; }
  u32 fired() const noexcept override { return fired_; }
  StickState sticks() const noexcept override { return sticks_; }
  ControllerKind controller() const noexcept override { return controller_; }
  InputArbitrator& arbitrator() noexcept override { return arbitrator_; }
  const InputArbitrator& arbitrator() const noexcept override { return arbitrator_; }

  void filter_game_states(void* states, int count) const noexcept;

 private:
  u32 held_ = 0;
  u32 pressed_ = 0;
  u32 released_ = 0;
  u32 repeat_ = 0;
  u32 fired_ = 0;
  i32 repeat_countdown_ = 0;
  StickState sticks_{};
  ControllerKind controller_ = ControllerKind::Pro;
  InputArbitrator arbitrator_{};
};

NpadInput& npad_input() noexcept;

}  // namespace gz::platform
