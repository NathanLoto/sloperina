#pragma once

#include "app/feature.hpp"

namespace gz {
class StringSink;
}

namespace gz::features {

// Where Link voids out (FINDINGS 9.8): the game's ground map round Link, its deadly cells, the
// 8 unit fence Link has to stay in once there's no mapped ground under him and where that fence
// moves, the map's outer box and the placed void areas.
class VoidMapFeature final : public app::Feature {
 public:
  constexpr VoidMapFeature() noexcept = default;

  std::string_view name() const noexcept override { return "voidmap"; }
  void on_frame(bool menu_open) noexcept override;
  void on_overlay(render::Overlay3D& ov) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;
  void on_settings(app::SettingsVisitor& s) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_voidmap(std::string_view args, StringSink& out) noexcept;

  // "on the map", "off the map  6.8 of 8.0", "VOID  deadly cell"...
  void status_text(StringSink& out) const noexcept;
  // Probe C's ray phase (0..9) the frame Link last voided far from the ground, shown or not; -1
  // before any.
  i32 voided_phase() const noexcept;

  bool shown = false;
  bool show_ground = false;  // edges of the mapped ground
  bool show_deadly = true;   // deadly cells, as columns
  bool show_ring = true;     // the 8 unit fence round probe C's point
  bool show_shift = true;    // ground tiles: green where the fence moves, red where it stays
  bool show_areas = true;    // placed void areas
  bool show_bounds = true;   // the ground map's outer box (+5 margin)
  bool xray = false;         // also where the scenery is in front
};

extern constinit VoidMapFeature g_voidmap;
inline VoidMapFeature& voidmap_feature() noexcept { return g_voidmap; }

}  // namespace gz::features
