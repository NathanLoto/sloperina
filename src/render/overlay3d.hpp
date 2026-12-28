#pragma once

#include <array>
#include <optional>
#include <string_view>

#include "core/containers.hpp"
#include "core/math.hpp"
#include "core/string.hpp"
#include "core/triple_buffer.hpp"
#include "core/types.hpp"
#include "render/overlay_palette.hpp"

namespace gz::render {

// Every overlay colour (the `rgba` fields and arguments) is packed 0xAARRGGBB (rgba_to_gpu()).

// Who draws a line or face. The shared lists keep this order: the lines of the placer, the save
// position, drowned animals' respawn points, the markers, the cucco trail, the rest, the hookshot
// capsule, void out, guard vision, interaction ranges, hitboxes, then the air walls and void areas; the
// faces of void out, guard vision, interaction ranges, hitboxes, the trail, then the void areas.
// When a list is full the later ones are cut.
enum class OverlaySource : u8 {
  Placer,
  SavePos,
  Respawn,
  Markers,
  Trail,
  Other,
  HookshotCapsule,
  VoidMap,
  Guards,
  Interact,
  Hitboxes,
  Walls,
};

// Lines and faces without `depth_test` are hidden where Link is nearer, when the list has a
// `link_box`.
struct OverlayLine {
  Vec3 a{};
  Vec3 b{};
  u32 rgba = 0;
  f32 width = 0.0f;
  bool depth_test = false;  // hidden where the scenery is nearer
  bool xray = false;
  bool hit = false;  // drawn at the list's hit_fade
  u8 rank = 0;       // its place in the list (OverlaySource)

  constexpr bool hookshot_capsule() const noexcept {
    return rank == static_cast<u8>(OverlaySource::HookshotCapsule);
  }
};

// A triangle a, b, c; with `parallelogram`, the parallelogram a, b, b + c - a, c.
struct OverlayTri {
  Vec3 a{};
  Vec3 b{};
  Vec3 c{};
  u32 rgba = 0;
  bool depth_test = false;  // hidden where the scenery is nearer
  bool xray = false;
  bool parallelogram = false;
  bool hit = false;  // drawn at the list's hit_fade
  u8 rank = 0;       // its place in the list (OverlaySource)
  u16 mark = 0;      // a void area's: the walls' lines in the list before its own
};

struct OverlayBar {
  uptr id = 0;
  Vec3 base_pos{};
  Vec3 world_pos{};
  i32 hp = 0;
  i32 max_hp = 0;
  f32 hp_frac = 0.0f;
  // The bar's colours are fixed by the renderer (red fill and gold damage trail).
  i32 probe_slot = 0;
  bool xray = false;
  FixedString<32> label{};
};

struct OverlayLabel {
  Vec3 pos{};
  u32 rgba = 0;
  FixedString<32> text{};
};

// Link's box on the picture: x and y 0..1 (y down) round it, and its front, back and floor as
// depth planes, depth = p[0] x + p[1] y + p[2].
struct OverlayLinkBox {
  f32 x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
  std::array<f32, 3> front{}, back{}, ground{};
};

inline constexpr usize kMaxOverlayLines = 2048;
// Room for every feature's own face budget at once: void out 960, void areas 160, guards 1200,
// interaction ranges 900, hitboxes 2400, cucco trail 384.
inline constexpr usize kMaxOverlayTris = 960 + 160 + 1200 + 900 + 2400 + 384;
inline constexpr usize kMaxOverlayBars = 32;
inline constexpr usize kMaxOverlayLabels = 64;

struct Overlay3DList {
  Mat44 view_proj = Mat44::zero();
  bool has_camera = false;
  std::optional<OverlayLinkBox> link_box{};
  FixedVec<OverlayLine, kMaxOverlayLines> lines{};
  FixedVec<OverlayTri, kMaxOverlayTris> tris{};
  FixedVec<OverlayBar, kMaxOverlayBars> bars{};
  FixedVec<OverlayLabel, kMaxOverlayLabels> labels{};
  // World overlays fade as a group, with a separate opacity for hitboxes.
  f32 fade = 0.0f;
  f32 hit_fade = 0.0f;
  bool keep_hookshot_capsule = false;

  constexpr f32 line_fade(const OverlayLine& line) const noexcept {
    const f32 base = keep_hookshot_capsule && line.hookshot_capsule() ? 1.0f : fade;
    return base * (line.hit ? hit_fade : 1.0f);
  }

  // Once the rest has faded, hold only the capsule and its camera.
  void retain_hookshot_capsule() noexcept {
    lines.erase_if([](const OverlayLine& line) noexcept { return !line.hookshot_capsule(); });
    tris.clear();
    bars.clear();
    labels.clear();
  }

  void clear() noexcept {
    has_camera = false;
    keep_hookshot_capsule = false;
    link_box.reset();
    lines.clear();
    tris.clear();
    bars.clear();
    labels.clear();
  }

  // Copies o, its lists' elements only.
  void copy_active_from(const Overlay3DList& o) noexcept {
    view_proj = o.view_proj;
    has_camera = o.has_camera;
    link_box = o.link_box;
    lines.assign_active(o.lines);
    tris.assign_active(o.tris);
    bars.assign_active(o.bars);
    labels.assign_active(o.labels);
    fade = o.fade;
    hit_fade = o.hit_fade;
    keep_hookshot_capsule = o.keep_hookshot_capsule;
  }
};

struct ProjectedLine {
  Vec2 a{};
  Vec2 b{};
  f32 za = 0.0f;
  f32 zb = 0.0f;
  f32 wa = 0.0f;    // clip-space w of each end (distance ahead of the camera)
  f32 wb = 0.0f;
  f32 near = 0.0f;  // the smaller of the two
};

// Unified 3D world-space overlay builder shared by all visualization features. A line is kept only
// if some of it is on the picture of the camera set first (none: no line is kept); only those count
// against the list's size.
class Overlay3D {
 public:
  constexpr explicit Overlay3D(Overlay3DList& list) noexcept : list_(list) {}

  void set_camera(const Mat44& view_proj) noexcept {
    list_.view_proj = view_proj;
    list_.has_camera = true;
  }

  void line(Vec3 a, Vec3 b, u32 rgba, bool depth_test = false, f32 width = 2.0f,
            bool xray = false) noexcept;
  void tri(Vec3 a, Vec3 b, Vec3 c, u32 rgba, bool depth_test = false, bool xray = false) noexcept;
  // The parallelogram a, b, c, d (d = a + c - b), as one face.
  void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d, u32 rgba, bool depth_test = false,
            bool xray = false) noexcept;
  void box(Vec3 lo, Vec3 hi, u32 rgba, bool depth_test = false, f32 width = 2.0f,
           bool xray = false) noexcept;
  void ring(Vec3 center, f32 radius, u32 segments, u32 rgba, bool depth_test = false,
            f32 width = 2.0f, bool xray = false) noexcept;
  void beam(Vec3 base, f32 radius, f32 height, u32 rgba, bool depth_test = false,
            f32 width = 2.0f, bool xray = false) noexcept;
  void set_link_box(std::optional<OverlayLinkBox> box) noexcept { list_.link_box = box; }
  // Marks the lines and faces added from now on as `hit`, and as OverlaySource::Other's until
  // set_source. The runtime calls set_hit(false) before each feature draws.
  void set_hit(bool hit) noexcept {
    set_source(OverlaySource::Other);
    hit_ = hit;
  }
  // The lines and faces added from now on are `source`'s: they take their place in the lists, and
  // past a list's size those of later sources make way for them, the last added first.
  void set_source(OverlaySource source) noexcept;
  // With OverlaySource::Walls: a void area's faces from here on are dropped when the lines its
  // outline began with did not fit (the walls stop once the list is full).
  void begin_group() noexcept { group_mark_ = walls_lines_; }
  const Mat44* view_proj() const noexcept { return list_.has_camera ? &list_.view_proj : nullptr; }
  void bar(const OverlayBar& b) noexcept;
  void label(Vec3 pos, std::string_view text, u32 rgba) noexcept;

  usize line_count() const noexcept { return list_.lines.size(); }
  usize tri_count() const noexcept { return list_.tris.size(); }
  usize bar_count() const noexcept { return list_.bars.size(); }
  usize label_count() const noexcept { return list_.labels.size(); }

 private:
  // Since the list was last put in order: [later, evict) holds the later sources' items (in order),
  // [evict, from) items added while it was full, in their places (the latest first), [from, end)
  // those added while there was room.
  struct Pending {
    usize later = 0;
    usize evict = 0;
    usize from = 0;
  };
  template <typename T, usize N>
  bool add(FixedVec<T, N>& v, Pending& p, const T& item) noexcept;

  Overlay3DList& list_;
  bool hit_ = false;
  OverlaySource source_ = OverlaySource::Other;
  Pending lines_at_{};
  Pending tris_at_{};
  u16 walls_lines_ = 0;
  u16 group_mark_ = 0;
};

// Whether some of the line a-b is on the picture of view_proj: in front of the near plane and of
// the camera's 0.05, and inside the picture's edges.
bool line_on_picture(const Mat44& vp, Vec3 a, Vec3 b) noexcept;

// Draws onto an Overlay3D within a line and a face budget, depth-tested, or through the scenery
// when xray. Lines and faces past their budget are dropped.
class BudgetedOverlay {
 public:
  struct Style {
    usize max_lines = 0;
    usize max_faces = 0;
    f32 line_width = 2.0f;
    f32 face_alpha = 1.0f;  // the alpha of faces drawn without one
  };

  constexpr BudgetedOverlay() noexcept = default;
  constexpr BudgetedOverlay(Overlay3D& ov, bool xray, const Style& style) noexcept
      : ov_(&ov), xray_(xray), style_(style) {}
  // Draws nothing but counts the lines and faces within the budget.
  static constexpr BudgetedOverlay counting(const Style& style) noexcept {
    BudgetedOverlay b;
    b.style_ = style;
    return b;
  }

  void line(Vec3 a, Vec3 b, u32 rgb) noexcept {
    if (lines_ >= style_.max_lines)
      return;
    ++lines_;
    if (ov_)
      ov_->line(a, b, rgb, !xray_, style_.line_width, xray_);
  }
  void tri(Vec3 a, Vec3 b, Vec3 c, u32 rgb) noexcept { tri(a, b, c, rgb, style_.face_alpha); }
  void tri(Vec3 a, Vec3 b, Vec3 c, u32 rgb, f32 alpha) noexcept {
    if (take_face())
      ov_->tri(a, b, c, palette::with_alpha(rgb, alpha), !xray_, xray_);
  }
  // The parallelogram a, b, c, d (d = a + c - b), as one face.
  void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d, u32 rgb, f32 alpha) noexcept {
    if (take_face())
      ov_->quad(a, b, c, d, palette::with_alpha(rgb, alpha), !xray_, xray_);
  }

  usize lines() const noexcept { return lines_; }
  usize faces() const noexcept { return faces_; }
  usize lines_left() const noexcept { return style_.max_lines - lines_; }
  bool lines_full() const noexcept { return lines_ >= style_.max_lines; }

 private:
  bool take_face() noexcept {
    if (faces_ >= style_.max_faces)
      return false;
    ++faces_;
    return ov_ != nullptr;
  }

  Overlay3D* ov_ = nullptr;
  bool xray_ = false;
  Style style_{0, 0, 0.0f, 0.0f};
  usize lines_ = 0;
  usize faces_ = 0;
};

// Projects a world-space point into pixel coordinates (returns nullopt if behind near plane).
std::optional<Vec2> project_world_point(const Mat44& vp, Vec3 world, i32 screen_w,
                                        i32 screen_h) noexcept;

// Clips a 3D segment against the camera near plane (w >= eps) and projects to pixel space + NDC depth.
std::optional<ProjectedLine> clip_and_project_line(const Mat44& vp, Vec3 a, Vec3 b, i32 screen_w,
                                                   i32 screen_h) noexcept;

// Link's box for feet position `feet`: `radius` each way round him, square to the camera, from
// just over his feet to `top`. nullopt when the camera is inside it or it is off the picture.
std::optional<OverlayLinkBox> link_box_on_picture(const Mat44& vp, Vec3 feet, f32 radius,
                                                  f32 top) noexcept;

TripleBuffer<Overlay3DList>& overlay3d_channel() noexcept;

}  // namespace gz::render
