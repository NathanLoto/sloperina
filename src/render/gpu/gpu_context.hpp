#pragma once

#include <algorithm>
#include <array>
#include <string_view>

#include "core/math.hpp"
#include "core/types.hpp"
#include "platform/time.hpp"
#include "render/ui_frame.hpp"
#include "render/game_font.hpp"
#include "render/game_image.hpp"
#include "render/gpu_ui.hpp"
#include "render/overlay3d.hpp"
#include "render/ui_curves.hpp"
#include "render/ui_theme.hpp"

namespace gz::render::gpu {

inline constexpr usize kMaxQuads = 4096;
// A frame's colour mappings (push_game_pic_mapped), besides the plain material.
inline constexpr usize kMaxMaterials = 8;
// Colours a frame's depth-tested quads may have: each is a layer pass, composited at the end
// (its element is one of the last kLayerColours).
inline constexpr usize kLayerColours = 16;
inline constexpr usize kMaskQuads = 4;  // the Link mask's, before the layer colours'
inline constexpr usize kFrameQuads = kMaxQuads - kLayerColours - kMaskQuads;
inline constexpr i32 kAtlasW = 1024;
inline constexpr i32 kAtlasH = 1024;
inline constexpr usize kAtlasBpp = 2;  // RG8: luminance, alpha
inline constexpr usize kAtlasStride = static_cast<usize>(kAtlasW) * kAtlasBpp;

struct AtlasEntry {
  u32 key = 0;
  i32 x = 0;
  i32 y = 0;
  i32 w = 0;
  i32 h = 0;
};

struct Quad {
  f32 x = 0.0f;
  f32 y = 0.0f;
  f32 w = 0.0f;
  f32 h = 0.0f;
  f32 m00 = 0.0f;
  f32 m01 = 0.0f;
  f32 m10 = 0.0f;
  f32 m11 = 0.0f;
  // Transparent by default (GpuColor{} is opaque white) so g_quads stays all-zero, in .bss.
  GpuColor c[4]{{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
  f32 u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
  bool textured = false;
  bool custom_xform = false;  // false -> identity 2x2 matrix (keeps g_quads in .bss)
  u8 tex_slot = 0;  // 0 = RG8 glyph/shape atlas, 1 = RGBA8 game icon atlas, 2..4 = controller
                    // pics, 5 = the depth layer
  // Third matrix column and the z row (clip z from the quad's own x, y): world faces and
  // depth-tested lines.
  f32 m02 = 0.0f, m12 = 0.0f;
  f32 m20 = 0.0f, m21 = 0.0f, m22 = 0.0f, z = 0.0f;
  bool depth_tested = false;  // drawn into its colour's layer against the scene's depth
  bool scene = false;         // depth_tested: against the whole scene, else against Link alone
  bool mask = false;          // drawn with the Link mask material
  bool world = false;         // its matrix gives world points: drawn with the camera's view
  bool triangle = false;      // only (0, 0), (w, 0), (0, h)
  u8 layer = 0;
  u8 material = 0;  // 0 the plain material, else 1 + one of the frame's colour mappings
};

constexpr usize round_up(usize v, usize a) noexcept { return (v + a - 1u) & ~(a - 1u); }

inline GpuColor rgb_to_gpu(u32 rgb, f32 alpha = 1.0f) noexcept {
  return GpuColor{
      .r = static_cast<f32>((rgb >> 16) & 0xFFu) / 255.0f,
      .g = static_cast<f32>((rgb >> 8) & 0xFFu) / 255.0f,
      .b = static_cast<f32>(rgb & 0xFFu) / 255.0f,
      .a = alpha,
  };
}

inline GpuColor rgba_to_gpu(u32 rgba) noexcept {
  return GpuColor{
      .r = static_cast<f32>((rgba >> 16) & 0xFFu) / 255.0f,
      .g = static_cast<f32>((rgba >> 8) & 0xFFu) / 255.0f,
      .b = static_cast<f32>(rgba & 0xFFu) / 255.0f,
      .a = static_cast<f32>((rgba >> 24) & 0xFFu) / 255.0f,
  };
}

struct Rg8 {
  u8 lum, alpha;
};
constexpr u8 cov8(f32 c) noexcept { return static_cast<u8>(c * 255.0f + 0.5f); }

// Fills a w x h RG8 atlas rect at (ax, ay); `f(px_x, px_y)` (pixel centres) returns the texel.
template <typename F>
void paint_rg8(u8* base, i32 ax, i32 ay, i32 w, i32 h, F&& f) noexcept {
  for (i32 y = 0; y < h; ++y) {
    u8* row = base + static_cast<usize>(ay + y) * kAtlasStride + static_cast<usize>(ax) * 2u;
    for (i32 x = 0; x < w; ++x) {
      const Rg8 t = f(static_cast<f32>(x) + 0.5f, static_cast<f32>(y) + 0.5f);
      row[static_cast<usize>(x) * 2u] = t.lum;
      row[static_cast<usize>(x) * 2u + 1u] = t.alpha;
    }
  }
}

inline f32 dist_seg(f32 px, f32 py, f32 ax, f32 ay, f32 bx, f32 by) noexcept {
  const f32 abx = bx - ax;
  const f32 aby = by - ay;
  const f32 apx = px - ax;
  const f32 apy = py - ay;
  const f32 len2 = abx * abx + aby * aby;
  const f32 t = len2 > 1e-6f ? std::clamp((apx * abx + apy * aby) / len2, 0.0f, 1.0f) : 0.0f;
  const f32 dx = apx - abx * t;
  const f32 dy = apy - aby * t;
  return fast_sqrtf(dx * dx + dy * dy);
}

// Screen pixels per font pixel: the menu's size (2x, 2.5x, 3x) or, at auto, 1x per 360 lines of
// the visible area (3x at 1080), never more than 3x.
inline f32 compute_fp_px(i32 scale_units, i32 area_h) noexcept {
  const i32 auto_scale = std::clamp(area_h / 360, 1, 3);
  const i32 units = std::min(scale_units > 0 ? scale_units : auto_scale * kScaleOne, 3 * kScaleOne);
  return static_cast<f32>(units) / static_cast<f32>(kScaleOne);
}

inline f32 ticks_to_ms(u64 dt) noexcept {
  const u64 freq = platform::tick_frequency();
  return freq ? (static_cast<f32>(dt) * 1000.0f / static_cast<f32>(freq)) : 0.0f;
}

// --- Core submission & atlas helpers (gpu_draw.cpp, gpu_atlas.cpp) -----------------------------------------
usize quad_count() noexcept;
void push_quad(const Quad& q) noexcept;
bool icon_is_uploaded(i32 slot) noexcept;
bool ctrl_tex_ready(int dev) noexcept;

void push_rect_corners(f32 x, f32 y, f32 w, f32 h, const std::array<GpuColor, 4>& c) noexcept;
// A rect in rgb whose corners (top left, top right, bottom left, bottom right) have these alphas.
void push_rect_alphas(f32 x, f32 y, f32 w, f32 h, u32 rgb, const std::array<f32, 4>& alpha) noexcept;
void push_rect(f32 x, f32 y, f32 w, f32 h, GpuColor c) noexcept;
Quad make_quad(f32 x, f32 y, f32 w, f32 h, GpuColor c) noexcept;
void push_rect_outline(f32 x, f32 y, f32 w, f32 h, f32 t, GpuColor c) noexcept;
void draw_band(f32 x, f32 y, f32 w, f32 h, f32 fl, f32 fr, f32 ft, f32 fb, f32 alpha) noexcept;

const AtlasEntry* get_or_paint_shape(u32 key, i32 w, i32 h,
                                     void (*paint)(u8* base, i32 ax, i32 ay, i32 w,
                                                   i32 h) noexcept) noexcept;
const AtlasEntry* get_or_paint_shape_arg(
    u32 key, i32 w, i32 h,
    void (*paint)(u8* base, i32 ax, i32 ay, i32 w, i32 h, const void* arg) noexcept,
    const void* arg) noexcept;

void push_ctrl_image(int dev, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& st, GpuColor col) noexcept;
// One of the game's pictures (game_image.hpp's shared batch): whether it can be drawn, and drawn as a
// w x h quad at (x, y), its part crop (s0, t0, s1, t1), times col.
bool game_pic_ready(GamePic pic) noexcept;
void push_game_pic(GamePic pic, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& crop, GpuColor col) noexcept;
// As push_game_pic, the picture's black and white mapped to `black` and `white` (at `alpha`), as the
// game's materials do. Nothing when the frame has used all its mappings.
void push_game_pic_mapped(GamePic pic, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& crop, GpuColor black,
                          GpuColor white, f32 alpha) noexcept;
void push_atlas_entry(const AtlasEntry* ae, f32 x, f32 y, f32 w, f32 h, GpuColor c) noexcept;
// A glyph's atlas entry, its shadow (gz's: em / 14 pixels right and down) baked in; or the glyph alone.
const AtlasEntry* get_atlas_glyph(const RasterGlyph& rg) noexcept;
const AtlasEntry* get_atlas_glyph_plain(const RasterGlyph& rg) noexcept;

// A full atlas (a lookup found no room) starts afresh at the next frame, once the GPU is done with
// both slots' copies of it.
void reset_full_atlas() noexcept;

f32 measure_text(std::string_view text, FontFace face, i32 px_h) noexcept;
// Draws `text` scaled uniformly by `scale` about its left edge / vertical centre.
void push_text_scaled(f32 x, f32 y, std::string_view text, FontFace face, i32 px_h, GpuColor c,
                      f32 scale = 1.0f) noexcept;
void push_text(f32 x, f32 y, std::string_view text, FontFace face, i32 px_h, GpuColor c) noexcept;
enum class GlyphShadow : u8 { Off, On };
// One glyph, pixel-aligned at pen x on `baseline`; its advance in 1/64 pixel.
i32 push_glyph(FontFace face, u32 cp, i32 px_h, f32 x, f32 baseline, GpuColor c,
               GlyphShadow shadow = GlyphShadow::On) noexcept;
// A run of text on `baseline` from x (one face, kerned, a missing character the regular '?'); its
// width.
f32 push_run(f32 x, f32 baseline, std::string_view text, FontFace face, i32 px_h, GpuColor c,
             GlyphShadow shadow = GlyphShadow::On) noexcept;
// Every quad pushed until it is set back to 1 is scaled by s about (ox, oy) (a row's text growing as
// the cursor comes to it).
void set_quad_scale(f32 s, f32 ox, f32 oy) noexcept;
void push_line(f32 x0, f32 y0, f32 x1, f32 y1, f32 width, GpuColor col) noexcept;
void push_tri_2d(f32 ax, f32 ay, f32 bx, f32 by, f32 cx, f32 cy, GpuColor col) noexcept;

// --- Scene depth (gpu_draw.cpp) ---------------------------------------------------------------
// Whether this frame has the scene's depth: the quads below are hidden where it's nearer (with
// `scene`) or where Link is nearer (without). Without it push_line_tested draws as push_line and
// push_world_face draws nothing.
bool scene_depth_active() noexcept;
// Whether the frame has Link's box, for the quads hidden only by him.
bool link_depth_active() noexcept;
// The camera the frame's world faces are seen with (row-major, z / w the game's depth 0..1).
void set_world_view(const Mat44& view_proj) noexcept;
// A line whose ends are at depths d0 and d1 (0 near .. 1 far, as the game's depth buffer).
void push_line_tested(f32 x0, f32 y0, f32 d0, f32 x1, f32 y1, f32 d1, f32 width, GpuColor col,
                      bool scene) noexcept;
// The world parallelogram corner, corner + u, corner + u + v, corner + v (or with `triangle` only
// corner, corner + u, corner + v).
void push_world_face(Vec3 corner, Vec3 u, Vec3 v, bool triangle, GpuColor col,
                     bool scene) noexcept;

// --- Shapes (gpu_shapes.cpp) -------------------------------------------------------------------
void draw_disc(f32 cx, f32 cy, f32 radius, GpuColor col) noexcept;
void draw_centred_glyph(u32 cp, i32 em, f32 cx, f32 cy, GpuColor col, bool shadow = false) noexcept;
// gz's shapes as its game style draws them: a chevron of height h pointing dir (0 right,
// 1 left, 2 up, 3 down) with its middle at (cx, cy); a thin cross or plus; the folder, floppy and padlock
// icons in a w x h place; the rounded checkbox (on: the game's gold with a tick); a button glyph centred
// on (cx, cy) over its shadow.
void draw_gz_chevron(int dir, f32 h, f32 cx, f32 cy, GpuColor col) noexcept;
void draw_gz_cross(bool plus, i32 size, f32 cx, f32 cy, GpuColor col) noexcept;
void draw_gz_boxed_icon(u8 c, f32 x, f32 y, f32 w, f32 h, GpuColor col) noexcept;
void draw_gz_checkbox(f32 x, f32 y, i32 size, bool on, GpuColor col) noexcept;
void draw_gz_centred_glyph(u32 cp, i32 gem, f32 cx, f32 cy, GpuColor col) noexcept;
// gz's icons as characters in a line of text (the checkbox 0x01/0x02, render::gfx_icon's codes, the
// game's picture 0x0E and its number): a cell of the text's em wide, two when 0x03 follows.
bool is_text_icon(u8 k) noexcept;
// The bytes the icon at `at` takes and its cells.
usize text_icon_len(std::string_view text, usize at, int& cells) noexcept;
f32 text_cell_w(i32 px_h) noexcept;
// Draws icon k in `cells` cells from `left`, its middle at mid_y; returns its width.
f32 draw_text_icon(u8 k, int cells, f32 left, f32 mid_y, i32 em, GpuColor col, bool draw) noexcept;

// --- Panel & overlay emitters ------------------------------------------------------------------
void emit_menu_panel_gpu(const TextPanel& panel, i32 tex_w, i32 tex_h) noexcept;
// The control guide's lines on their band across the picture's foot, at alpha.
void emit_guide_band_gpu(std::string_view text, i32 tex_w, i32 tex_h, f32 fp_px, f32 alpha) noexcept;
i32 menu_rows_for(i32 area_h, f32 fp_px, MenuPosition position) noexcept;
// The gz equipment picker (link > equips), drawn as the game's item wheel.
void emit_quick_pick_gpu(const QuickPickFrame& pick, i32 tex_w, i32 tex_h, f32 fp_px) noexcept;
// The watches and the input display; returns the watches' top edge when they're in the bottom-right
// corner (the notices go above them), else -1.
f32 emit_hud_widgets_gpu(const UiFrame& frame, i32 tex_w, i32 tex_h, f32 fp_px,
                         f32 band_op) noexcept;
void emit_hud_overlays_gpu(const UiFrame& frame, f32 watches_top, i32 tex_w, i32 tex_h, f32 fp_px) noexcept;
// The world overlays, under the panels: with `panels`, their share of the frame's quads is kept.
void emit_overlay3d_gpu(const Overlay3DList& ov, i32 tex_w, i32 tex_h, bool panels,
                        bool pause_icon) noexcept;
// The controls bar is still fading out (drawn with nothing else).
bool guide_fading() noexcept;
// Frame advance's pause icon, under the panels.
void emit_pause_icon_gpu(const PauseIconState& pause, i32 tex_w, i32 tex_h) noexcept;

}  // namespace gz::render::gpu
