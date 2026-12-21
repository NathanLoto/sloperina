#include "features/debug/voidphase.hpp"

#include <array>

#include "app/ui/builder.hpp"
#include "game/env.hpp"
#include "game/link.hpp"
#include "game/offsets.hpp"
#include "platform/log.hpp"
#include "render/ui_frame.hpp"

namespace gz::features {

namespace {

// Link moved further than this in one frame: a pull, clip or warp (a position or memfile load, or a
// scene's, counts too).
constexpr f32 kBigMove = 4.0f;
constexpr i32 kRearm = 30;

// off, 0 to 9, cycle (choice 0, 1..10, 11)
constexpr std::array<std::string_view, 12> kNames{"off", "0", "1", "2", "3", "4",
                                                  "5",   "6", "7", "8", "9", "cycle"};

// Probe C's phase at [[Link+0x270]+kCompProbe]+kProbeCPhase, both builds (FINDINGS 9.8, 9.25). The game
// counts it on (phase < 9 ? phase + 1 : 0) before the probe fires, so it's written one behind. It only
// counts on while probe C has a remembered point; without one the game sets it to 0 and fires all 64
// rays.
void write_phase(i32 phase) noexcept {
  const auto& env = game::active_env();
  const uptr link = game::link_actor();
  if (!env || !link)
    return;
  const uptr probe =
      env.follow(link, {game::off::kActorComponents, game::off::kCompProbe}).value_or(0);
  if (game::aligned_ptr(probe) &&
      env.mem->is_mapped(probe + game::off::kProbeCPhase, 4, platform::MemPerm::ReadWrite))
    (void)env.mem->write<u32>(probe + game::off::kProbeCPhase, static_cast<u32>((phase + 9) % 10));
}

}  // namespace

constinit VoidPhaseFeature g_voidphase{};

void VoidPhaseFeature::set(i32 setting) noexcept {  // (the menu item logs the change)
  setting_ = setting;
  next_ = 0;
  now_ = -1;
  grounded_ = 0;
}

void VoidPhaseFeature::on_frame(bool /*menu_open*/) noexcept {
  if (setting_ == kOff)
    return;
  const auto lp = game::link_drawn_pos();
  if (!lp) {
    had_last_ = false;
    return;
  }
  const f32 moved_sq = had_last_ ? dist_sq(*lp, last_) : 0.0f;
  last_ = *lp;
  had_last_ = true;
  if (now_ >= 0 && moved_sq > kBigMove * kBigMove) {  // the move: left to count on from here
    const f32 moved = fast_sqrtf(moved_sq);
    const double m = static_cast<double>(moved);
    platform::log_printf("void probe phase %d: Link moved %.1f m in a frame", now_, m);
    render::post_noticef("void probe phase %d: Link moved %.1f m in a frame", now_, m);
    now_ = -1;
    grounded_ = 0;
    return;
  }
  if (now_ < 0) {  // set again once he's stood on the ground a while
    grounded_ = game::read_link_state().ground == 1 ? grounded_ + 1 : 0;
    if (grounded_ < kRearm)
      return;
    now_ = setting_ == kCycle ? next_ : setting_;
    if (setting_ == kCycle)
      next_ = (next_ + 1) % 10;
    platform::log_printf("void probe phase %d: set", now_);
  }
  write_phase(now_);
}

void VoidPhaseFeature::on_menu(app::MenuBuilder& root) noexcept {
  root.submenu("debug", [this](app::MenuBuilder& d) {
    d.submenu("tests", [this](app::MenuBuilder& t) {
      t.heading("void probe")
          .choice(
              "void probe phase", [this]() noexcept { return setting() + 1; },
              [this](i32 choice) noexcept { set(choice - 1); }, kNames)
          .hint("Link's void probe phase, kept until he's moved over 4 m in a frame (logged), then "
                "again once he's back on the ground; cycle: 0 to 9, the next after each such move")
          .log_label("void probe phase:")
          .end_group();
    });
  });
}

}  // namespace gz::features
