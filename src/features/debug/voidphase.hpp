#pragma once

#include "app/feature.hpp"
#include "core/math.hpp"
#include "core/types.hpp"

namespace gz::features {

// Void probe phase (debug > tests > void probe > void probe phase). Link's ground probe keeps the
// nearest grid ground it has found (probe C) and fires 6 or 7 of its 64 rays a frame, which ones by a
// phase counting 0..9 (FINDINGS 9.8). When Link is moved far in one frame (pulled, clipped through a
// wall, warped) and the probe straight down misses, whether he voids depends on what the next frames'
// rays find, so on that phase. This sets the phase every frame, so the move happens with the chosen
// one, and logs it on the frame of the move (over kBigMove in a frame). The phase is then left to
// count on until Link has stood on the ground again for kRearm frames in a row, then set again.
class VoidPhaseFeature final : public app::Feature {
 public:
  static constexpr i32 kOff = -1;
  static constexpr i32 kCycle = 10;  // 0 to 9, the next after each big move

  constexpr VoidPhaseFeature() noexcept = default;

  std::string_view name() const noexcept override { return "voidphase"; }
  void on_frame(bool menu_open) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;

  i32 setting() const noexcept { return setting_; }
  void set(i32 setting) noexcept;

 private:
  i32 setting_ = kOff;
  i32 next_ = 0;      // cycle: the next phase
  i32 now_ = -1;      // the phase being set; -1 while it's left to count on
  i32 grounded_ = 0;  // frames in a row on the ground while it's left to count on
  Vec3 last_{};
  bool had_last_ = false;
};

extern constinit VoidPhaseFeature g_voidphase;

}  // namespace gz::features
