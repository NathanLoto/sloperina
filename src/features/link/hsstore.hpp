#pragma once

#include <array>
#include <optional>

#include "app/feature.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "features/link/hss_points.hpp"
#include "game/hookshot.hpp"
#include "game/hss_native_predictor.hpp"
#include "game/camera.hpp"
#include "game/link.hpp"
#include "game/phive.hpp"

namespace gz::render {
struct HssFrame;
struct Overlay3DList;
}

namespace gz::features {

// The predictor never substitutes a raycast or other result when unbound.
constexpr std::string_view hss_native_wait_label(bool available,bool bound) noexcept {
  return !available?"native unavailable":
      !bound?"fire hookshot once to initialize":"";
}

// The game can preallocate both weapon records. Ownership, not record
// presence, determines the preferred weapon (as in resolve_preferred_hookshot).
// Stock -1 is an unavailable read, not evidence of an owned Longshot.
enum class HssAimWeapon : u8 { Unknown, Hookshot, Longshot };
constexpr HssAimWeapon hss_aim_weapon(i32 hook_stock, i32 long_stock,
    game::HookshotRecordPresence long_presence) noexcept {
  if (long_stock > 0) return HssAimWeapon::Longshot;
  if (long_stock == 0 || hook_stock > 0 ||
      long_presence == game::HookshotRecordPresence::Absent)
    return HssAimWeapon::Hookshot;
  return HssAimWeapon::Unknown;
}

// A release can be observed by the game a few frames after the input
// changes. Keep only a recent pre-release sample from the same record.
constexpr bool hss_fresh_aim_release(u32 frame,u32 aim_frame,uptr rec,uptr aim_rec) noexcept {
  return rec && rec==aim_rec && frame-aim_frame<=4u;
}

// Presentation-only bridge for the asynchronous query pipeline after item
// pause. A cached result is never submitted to the collision predictor.
struct HssPauseAimCache {
  struct Sample {
    Vec3 point{};
    game::HssCapsuleGeometry capsule{};
    game::HssAimContact outcome=game::HssAimContact::Unknown;
    u8 boundary=0;
    u32 frame=0;
    uptr rec=0, bullet=0, set=0;
  };
  std::optional<Sample> sample{};
  bool frozen=false;
  std::optional<u32> resumed_at{};
  void reset() noexcept { *this={}; }
  void remember(Sample s) noexcept {
    sample=s; frozen=false; resumed_at.reset();
  }
  bool pending(u32 frame) const noexcept {
    return resumed_at && frame-*resumed_at<=2u;
  }
  bool identity(uptr rec,uptr bullet,uptr set) const noexcept {
    return sample && rec && bullet && set && sample->rec==rec &&
        sample->bullet==bullet && sample->set==set;
  }
  bool near(Vec3 point) const noexcept {
    return sample && dist_sq(sample->point,point)<=0.01f*0.01f;
  }
  bool freeze(u32 frame,uptr rec,uptr bullet,uptr set,
      std::optional<Vec3> point={}) noexcept {
    if (!identity(rec,bullet,set) || (point && !near(*point)) ||
        (!frozen && !pending(frame) && frame-sample->frame>4u)) {
      reset(); return false;
    }
    frozen=true; resumed_at.reset();
    return true;
  }
  void resume(u32 frame) noexcept {
    if (frozen) { frozen=false; resumed_at=frame; }
    if (resumed_at && !pending(frame)) reset();
  }
  bool reuse(u32 frame,Vec3 point,uptr rec,uptr bullet,uptr set) const noexcept {
    return pending(frame) && identity(rec,bullet,set) && near(point);
  }
};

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
  void on_input(platform::InputArbitrator& arb) noexcept override;
  void on_ui_frame(render::UiFrame& ui) noexcept override;
  void on_overlay(render::Overlay3D& ov) noexcept override;
  void refresh_paused_capsule(render::Overlay3DList& list) noexcept;
  void on_menu(app::MenuBuilder& root) noexcept override;
  void on_settings(app::SettingsVisitor& v) noexcept override;
  std::span<const app::FeatureVerb> remote_verbs() const noexcept override;
  bool remote_hsstore(std::string_view args, StringSink& out) noexcept;

  // -1 unavailable, 0 no storage, 1 storage on either weapon.
  int have() const noexcept;
  // Whether `weapon_key`'s record holds storage now.
  bool storage_held(u32 weapon_key) const noexcept;
  // Prefer the active shot, then the weapon holding storage. nullopt while have() < 0.
  std::optional<HookshotState> read_state() const noexcept;
  // The hook out now near Link, else the furthest point the last shot's hook reached this session.
  std::optional<Vec3> hook_pos() const noexcept;
  bool force_available() const noexcept;
  bool set_storage_available() const noexcept;
  Result<void, game::HookshotError> set_storage_at(Vec3 pos, std::optional<u32> key = {}) noexcept;
  void sync_storage_state(u32 weapon_key, bool stored, bool preserve_accuracy = false) noexcept;

  bool show_overlay = false;
  bool show_hookshot_hitbox = false;
  bool show_status = false;
  bool show_status_coordinates = false;
  bool show_predictor = false;
  bool show_aim_coordinates = false;
  bool show_aim_confidence = false;
  // Session-only: do not persist verbose investigation logs.
  bool log_accuracy = false;
  bool log_aim_history = false;
  bool log_aim = false;
  bool log_contact = false;
  bool log_transitions = false;
  bool log_native = false;
  bool log_rejected_bodies = false;

 private:
  enum class Force : u8 { Off, Hit, Load };
  Force force_ = Force::Off;
  bool pressing_b_ = false;
  bool capsule_overlay_dirty_ = false;
  void set_force(Force mode) noexcept;
  void draw_capsules(render::Overlay3D& ov, Vec3 link) const noexcept;

  struct EditorStorage { u32 key; Vec3 pos; };
  usize editor_selection_ = 0;
  i32 editor_exponent_ = 0;
  u16 editor_page_ = 0xFFFFu;
  u32 editor_save_ticks_ = 0;
  bool editor_loaded_ = false;
  bool editor_dirty_ = false;
  bool editor_save_failed_ = false;
  enum class EditorPointAction : u8 { Create, Rename, Delete };
  EditorPointAction editor_action_ = EditorPointAction::Create;
  bool editor_confirm_delete_ = false;

  std::optional<EditorStorage> editor_held_storage() const noexcept;
  HssPoint* editor_selected() noexcept;
  std::optional<Vec3> editor_coordinates() const noexcept;
  bool editor_load_points() noexcept;
  void editor_mark_changed() noexcept;
  void editor_frame(bool menu_open) noexcept;
  bool editor_apply(Vec3 pos) noexcept;
  void editor_point_action() noexcept;
  bool editor_create_point(Vec3 pos) noexcept;
  void editor_create_at_current_point() noexcept;
  void editor_set_at_link() noexcept;
  void editor_hotkeys(platform::InputArbitrator& arb) noexcept;
  void editor_change_step(int direction) noexcept;
  void editor_rename() noexcept;
  void editor_change_coordinate(usize axis, int direction) noexcept;
  void editor_push(HssPushDirection direction) noexcept;
  bool editor_update_point(Vec3 pos) noexcept;
  void build_editor(app::MenuBuilder& menu) noexcept;

  // Only keep the position across this shot. The addresses identify the original
  // scene and weapon record and are never dereferenced after capture.
  struct LoadShot {
    Vec3 feet;
    uptr link;
    uptr rec;
    uptr scene;
    bool extending = false;
    bool cancel_sent = false;
  };

  // A save-load interruption can leave an enabled, suppressed idle
  // Bullet at Link's feet but with stale velocity. Never publish this
  // provisional identity as held or as a carried capsule.
  struct PendingLoadStorage {
    game::HookshotStorageContinuity continuity{};
    uptr link=0, scene=0;
    u32 ticks=0;
    bool saw_save=false;
  };

  enum class ContactRefresh : u8 { Live, Paused, Resuming };

  struct Track {
    uptr rec = 0;  // identity only, look it up again each frame
    game::HookshotStorage storage{};
    ContactRefresh contact_refresh = ContactRefresh::Live;
    std::optional<Vec3> traced_contact{};
    int have() const noexcept {
      if (!rec || storage.state == game::HookshotStorage::Unknown)
        return -1;
      return storage.state == game::HookshotStorage::Held ? 1 : 0;
    }
    bool last_active = false;
    bool shot_on = false;
    bool shot_used = false;
    bool shot_forced = false;
    u8 shot_states = 0;
    int shot_frames = 0;
    std::optional<LoadShot> load;
    std::optional<PendingLoadStorage> pending_load_storage;
  };

  // Read-only trial recording. One ID per shot, with a previous-shot ID
  // for matching the setup release to its subsequent activation.
  struct AccuracyAim {
    Vec3 point{};
    game::HssAimContact outcome=game::HssAimContact::Unknown;
    u8 boundary=0;
    u32 frame=0;
  };
  struct AccuracyTrace {
    uptr rec=0;
    u32 id=0, previous=0;
    u8 first_path=0;
  };
  std::array<AccuracyTrace,2> accuracy_{};
  std::array<std::optional<AccuracyAim>,2> accuracy_release_{};
  std::array<u32,2> accuracy_release_history_{};
  const char* accuracy_display_held_="unavailable";
  const char* accuracy_display_contact_="unknown";
  void fill_status_hud(render::HssFrame& hud) noexcept;
  u32 accuracy_next_id_=0, accuracy_last_completed_=0;
  void set_accuracy_logging(bool enabled) noexcept;
  void accuracy_start(usize i, uptr rec, bool carried) noexcept;
  void accuracy_finish(usize i) noexcept;
  void accuracy_abort(usize i, const char* reason) noexcept;
  void accuracy_mark(const char* outcome) noexcept;

  // Aim prediction state is separate from shot tracking and never modifies a live weapon.
  struct AimFrame {
    u32 frame = 0;
    u32 history_id = 0;
    game::LinkState link_state{};
    std::optional<Vec3> feet{};
    std::optional<game::CameraPose> camera{};
    std::optional<Vec3> estimate{};
    game::HssAimContact prediction = game::HssAimContact::Unknown;
    u8 boundary_mask = 0;
    std::optional<AccuracyAim> accuracy_display{};
    bool native_bound=false;
    bool aiming=false;
    HssAimWeapon weapon=HssAimWeapon::Unknown;
    std::optional<std::array<f32, 12>> weapon_r{};
    std::optional<std::array<f32, 12>> weapon_l{};
    std::array<std::optional<game::HookshotAimSample>, 2> weapons{};
  };
  u32 history_next_id_=0, history_id_=0, history_last_frame_=0;
  std::optional<Vec3> history_previous_estimate_{};
  void stop_aim_history() noexcept;
  void record_aim_history(AimFrame& frame,const game::HssAimQueryTrace& query) noexcept;
  std::optional<AimFrame> aim_previous_{};
  std::optional<AimFrame> aim_last_held_{};
  uptr aim_scene_ = 0;
  uptr aim_link_ = 0;
  FixedString<64> aim_map_{};
  HssPauseAimCache aim_pause_cache_{};
  u32 aim_ticks_ = 0;
  bool aim_inventory_ = false;
  std::array<bool, 2> aim_finished_{};
  std::array<std::optional<Vec3>, 2> shot_release_estimate_{};
  struct StoredPointCheck { Vec3 center; game::HssCapsuleGeometry geometry; u32 frame; };
  std::optional<StoredPointCheck> stored_point_check_{};
  std::optional<Vec3> aim_marker_{};
  std::optional<game::HssCapsuleGeometry> aim_capsule_{};
  game::HssAimContact aim_prediction_ = game::HssAimContact::Unknown;
  u8 aim_boundary_mask_ = 0;
  std::string_view aim_label_{};
  bool aim_frozen_=false;
  // A pause freezes the last completed display, not an in-flight query.
  void clear_aim_display() noexcept;
  void update_aim_prediction(bool menu_open) noexcept;
  void log_completed_aim_shot() noexcept;
  void trace_aim_frame(const AimFrame& f, const char* phase,
                       std::optional<usize> only = std::nullopt,
                       bool pre_release = false) noexcept;

  void weapon_frame(usize i) noexcept;
  void hook_track_frame() noexcept;

  // Read-only investigation. Never consulted by have(), force modes,
  // storage writes, the HUD or the native collision predictor.
  struct TransitionTrace {
    bool armed=false, shot_seen=false;
    int previous_have=-1;
    u32 ticks=0;
    uptr scene=0, link=0;
    FixedString<64> map{};
    std::optional<Vec3> last_confirmed{};
    std::optional<game::HookshotStorageProbe::Signals> previous{};
    std::optional<bool> contact{}, hookable{};
  };
  std::array<TransitionTrace,2> transition_trace_{};
  void trace_storage_transition() noexcept;

  // Copies of confirmed world-space storage only. No live object pointers
  // are retained for dereference and no cached contact is ever published.
  struct RetainedStorage {
    Vec3 pos{};
    game::HookshotStorageContinuity continuity{};
    std::optional<game::HookshotBodyCapsule> capsule{};
    uptr origin_scene=0; // identity only
    FixedString<64> origin_map{};
    bool crossed=false;
    u32 missing_frames=0;
  };
  std::array<std::optional<RetainedStorage>,2> retained_{};
  u32 storage_no_link_frames_=0;
  const game::HookshotStorageContinuity* storage_continuity(usize i) const noexcept {
    return retained_[i]? &retained_[i]->continuity:nullptr;
  }
  void update_retained_storage() noexcept;
  bool carried_storage(usize i) const noexcept {
    return retained_[i] && retained_[i]->crossed && track_[i].have()!=1;
  }
  bool any_carried_storage() const noexcept {
    return carried_storage(0) || carried_storage(1);
  }

  std::array<Track, 2> track_{};
  Vec3 hook_far_{};
  f32 hook_far_dist_ = 0.0f;
  bool have_hook_far_ = false;
  bool hook_shot_on_ = false;
};

extern constinit HsStoreFeature g_hsstore;
inline HsStoreFeature& hsstore_feature() noexcept { return g_hsstore; }

}  // namespace gz::features
