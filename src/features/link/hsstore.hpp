#pragma once

#include <array>
#include <optional>

#include "app/feature.hpp"
#include "core/math.hpp"
#include "game/hookshot.hpp"

namespace gz::features {

struct HookshotState {
  bool active = false;
  bool stored = false;  // storage held (of either weapon)
  u8 hook_state = 0;
  Vec3 aim_pos{};
};

class HsStoreFeature final : public app::Feature {
 public:
  constexpr std::string_view name() const noexcept override { return "hsstore"; }
  void on_frame(bool menu_open) noexcept override;
  void on_overlay(render::Overlay3D& ov) noexcept override;
  void on_menu(app::MenuBuilder& root) noexcept override;
  void on_settings(app::SettingsVisitor& v) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_hsstore(std::string_view args, StringSink& out) noexcept;

  // -1 no record, 0 no storage, 1 storage (the most of the longshot's and the hookshot's).
  int have() const noexcept;
  // Whether `weapon_key`'s record holds storage now.
  bool storage_held(u32 weapon_key) const noexcept;
  // The first weapon record's shot, with `stored` from have(); nullopt while have() < 0.
  std::optional<HookshotState> read_state() const noexcept;
  // The hook out now near Link, else the furthest point the last shot's hook reached this session.
  std::optional<Vec3> hook_pos() const noexcept;
  bool force_available() const noexcept;
  bool set_storage_available() const noexcept;
  Result<void, game::HookshotError> set_storage_at(Vec3 pos) noexcept;
  void sync_storage_state(u32 weapon_key, bool stored) noexcept;

  bool show_overlay = false;
  bool force_storage = false;

  // One weapon's shots: storage is the last shot ending with the hook never out of state 0, kept
  // until its ready flag is set again while idle.
  struct Track {
    bool stored = false;
    int have = -1;
    bool last_active = false;
    bool shot_on = false;
    bool shot_used = false;
    bool shot_forced = false;
    u8 shot_states = 0;
    int shot_frames = 0;
  };

 private:
  void weapon_frame(usize i) noexcept;
  void hook_track_frame() noexcept;

  std::array<Track, 2> track_{};
  Vec3 hook_far_{};
  f32 hook_far_dist_ = 0.0f;
  bool have_hook_far_ = false;
  bool hook_shot_on_ = false;
};

extern constinit HsStoreFeature g_hsstore;
inline HsStoreFeature& hsstore_feature() noexcept { return g_hsstore; }

}  // namespace gz::features
