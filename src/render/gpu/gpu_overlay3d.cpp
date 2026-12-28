#include <algorithm>
#include <array>

#include "core/string.hpp"
#include "render/gpu/gpu_context.hpp"

#include "render/scene_depth.hpp"

namespace gz::render::gpu {

namespace {

// The frame's quads kept for the panels drawn after the overlays: a full menu is some 1000 (a quad
// a character, and its box and cursor), and twice that while one menu fades out as the next comes
// in. The overlays share out the rest: the pause icon's few, the bars' (they say more than the
// lines do), and the faces and lines get what's left.
constexpr usize kPanelQuads = 2000;
constexpr usize kPauseQuads = 4;
constexpr usize kBarQuads = 80;     // the most a bar takes
constexpr usize kMaxBarsDrawn = 16;  // the nearest
constexpr usize kMaxLinesDrawn = 1400;
constexpr f32 kLineW = 2.4f;  // a line's solid middle (1080 lines)
constinit usize g_quad_end = kFrameQuads;  // this frame's overlays stop here

// The frame's overlay and render target.
struct View {
  const Overlay3DList& ov;
  i32 tex_w;
  i32 tex_h;
  f32 sw;
  f32 sh;
  f32 px_scale;     // pixels per 1080p pixel
  bool layered;     // scene depth is available: depth-tested shapes go through the world pass
  bool behind_link; // Link's depth is available: untested shapes go through the world pass
  usize for_lines;  // the quads the faces and lines may take
};

Vec2 to_screen(const View& v, const Vec4& c) noexcept {
  const f32 inv = 1.0f / c.w;
  return {(c.x * inv * 0.5f + 0.5f) * v.sw, (0.5f - c.y * inv * 0.5f) * v.sh};
}

// True when all three points are more than 64 px off the same side of the target.
bool outside(const View& v, const Vec2& a, const Vec2& b, const Vec2& c) noexcept {
  return (a.x < -64.0f && b.x < -64.0f && c.x < -64.0f) ||
         (a.x > v.sw + 64.0f && b.x > v.sw + 64.0f && c.x > v.sw + 64.0f) ||
         (a.y < -64.0f && b.y < -64.0f && c.y < -64.0f) ||
         (a.y > v.sh + 64.0f && b.y > v.sh + 64.0f && c.y > v.sh + 64.0f);
}

// A world triangle as 2D triangles, clipped at the near plane.
void push_soft_tri(const View& v, Vec3 a, Vec3 b, Vec3 c, GpuColor col) noexcept {
  constexpr f32 kNearW = 0.05f;
  const std::array<Vec4, 3> clip = {
      v.ov.view_proj.mul({a.x, a.y, a.z, 1.0f}),
      v.ov.view_proj.mul({b.x, b.y, b.z, 1.0f}),
      v.ov.view_proj.mul({c.x, c.y, c.z, 1.0f}),
  };
  std::array<Vec4, 4> poly{};
  int n_out = 0;
  for (int i = 0; i < 3; ++i) {
    const Vec4& cur = clip[i];
    const Vec4& nxt = clip[(i + 1) % 3];
    const bool cur_in = cur.w >= kNearW;
    const bool nxt_in = nxt.w >= kNearW;
    if (cur_in && n_out < 4)
      poly[n_out++] = cur;
    if (cur_in != nxt_in && n_out < 4) {
      const f32 t = (kNearW - cur.w) / (nxt.w - cur.w);
      poly[n_out++] = {
          cur.x + (nxt.x - cur.x) * t,
          cur.y + (nxt.y - cur.y) * t,
          cur.z + (nxt.z - cur.z) * t,
          kNearW,
      };
    }
  }
  if (n_out < 3)
    return;
  const Vec2 p0 = to_screen(v, poly[0]);
  const Vec2 p1 = to_screen(v, poly[1]);
  const Vec2 p2 = to_screen(v, poly[2]);
  if (!outside(v, p0, p1, p2))
    push_tri_2d(p0.x, p0.y, p1.x, p1.y, p2.x, p2.y, col);
  if (n_out == 4) {
    const Vec2 p3 = to_screen(v, poly[3]);
    if (!outside(v, p0, p2, p3))
      push_tri_2d(p0.x, p0.y, p2.x, p2.y, p3.x, p3.y, col);
  }
}

// 1. 3D translucent triangles (voidmap cells, guard cones, hitbox fills).
usize emit_tris(const View& v) noexcept {
  const usize start = quad_count();
  if (!v.layered)  // a face needs the scene's depth
    return 0;
  for (const auto& tr : v.ov.tris) {
    if (quad_count() - start + 2u > v.for_lines || quad_count() + 2u >= g_quad_end)
      break;
    GpuColor col = rgba_to_gpu(tr.rgba);
    col.a *= v.ov.fade * (tr.hit ? v.ov.hit_fade : 1.0f);
    if (col.a <= 0.0f)
      continue;
    if (tr.depth_test ? v.layered : v.behind_link) {
      push_world_face(tr.a, tr.b - tr.a, tr.c - tr.a, !tr.parallelogram, col, tr.depth_test);
      continue;
    }
    if (!tr.parallelogram) {
      push_soft_tri(v, tr.a, tr.b, tr.c, col);
      continue;
    }
    const Vec3 far_corner = tr.b + tr.c - tr.a;
    push_soft_tri(v, tr.a, tr.b, far_corner, col);
    push_soft_tri(v, tr.a, far_corner, tr.c, col);
  }
  return quad_count() - start;
}

// 2. 3D lines (smooth rotated anti-aliased GPU quads), the nearest first: full alpha within
// kFadeFrom metres, fading to kFadeTo over kFadeOver. At most kMaxLinesDrawn of the `budget`
// quads, and glows for the first kMaxGlows with what's left, all glows drawn under all lines.
void emit_lines(const View& v, usize budget) noexcept {
  constexpr f32 kFadeFrom = 15.0f;
  constexpr f32 kFadeOver = 45.0f;
  constexpr f32 kFadeTo = 0.45f;
  constexpr usize kMaxGlows = 500;
  constexpr f32 kGlowW = 9.0f;
  constexpr f32 kGlowAlpha = 0.22f;
  const usize n = v.ov.lines.size();
  usize n_lines = std::min(kMaxLinesDrawn, n);
  n_lines = std::min(budget, n_lines);
  usize n_glows = std::min(kMaxGlows, n);
  n_glows = std::min(budget - n_lines, n_glows);
  // Scene depth of a point `ahead` units in front, moved nearer by a margin: a wide one for lines
  // the scenery hides (they lie on surfaces), a narrow one for lines only Link hides.
  const auto& vp = v.ov.view_proj.m;
  const f32 depth_a = vp[2][0] * vp[3][0] + vp[2][1] * vp[3][1] + vp[2][2] * vp[3][2];
  const f32 depth_b = vp[2][3] - depth_a * vp[3][3];
  auto line_depth = [&](f32 ahead, bool scene) noexcept {
    const f32 margin = scene ? 0.30f + 0.01f * ahead : 0.03f + 0.003f * ahead;
    const f32 nearer = ahead - margin;
    return nearer < 0.01f ? 0.0f : std::clamp(depth_a + depth_b / nearer, 0.0f, 1.0f);
  };
  for (int pass = 0; pass < 2; ++pass) {
    const usize count = pass ? n_lines : n_glows;
    for (usize i = 0; i < count; ++i) {
      if (quad_count() + 1u >= g_quad_end)
        return;
      const auto& ln = v.ov.lines[i];
      const f32 fade = v.ov.line_fade(ln);
      if (fade <= 0.0f)
        continue;
      auto proj = clip_and_project_line(v.ov.view_proj, ln.a, ln.b, v.tex_w, v.tex_h);
      if (!proj.has_value())
        continue;
      if ((proj->a.x < -64.0f && proj->b.x < -64.0f) ||
          (proj->a.x > v.sw + 64.0f && proj->b.x > v.sw + 64.0f) ||
          (proj->a.y < -64.0f && proj->b.y < -64.0f) ||
          (proj->a.y > v.sh + 64.0f && proj->b.y > v.sh + 64.0f)) {
        continue;
      }
      GpuColor col = rgba_to_gpu(ln.rgba);
      const f32 far = std::clamp((proj->near - kFadeFrom) / kFadeOver, 0.0f, 1.0f);
      col.a *= (1.0f - (1.0f - kFadeTo) * far) * (pass ? 1.0f : kGlowAlpha) * fade;
      if (col.a <= 0.0f)
        continue;
      const f32 w = (pass ? kLineW : kGlowW) * v.px_scale;
      const bool tested = ln.depth_test ? v.layered : v.behind_link;
      // A hitbox's lines don't lie on the ground's cells: the narrow margin.
      const bool loose = ln.depth_test && !ln.hit;
      if (tested)
        push_line_tested(proj->a.x, proj->a.y, line_depth(proj->wa, loose), proj->b.x,
                         proj->b.y, line_depth(proj->wb, loose), w, col, ln.depth_test);
      else
        push_line(proj->a.x, proj->a.y, proj->b.x, proj->b.y, w, col);
    }
  }
}

// An HP bar on screen: its index in the overlay, its top-centre (0..1) and its distance.
struct ProjectedBar {
  usize idx = 0;
  f32 sx = 0.0f;
  f32 sy = 0.0f;
  f32 dist = 0.0f;
  usize probes = 0;  // its probes' place in project_bars
};

// Each enemy's lost part as it drains, by its actor, at present time (a held or paused picture's too):
// it stays kDrainWaitMs after a hit, then drains over kDrainMs, easing out; a second hit drains on
// from where the first got to.
constexpr f32 kDrainWaitMs = 280.0f;
constexpr f32 kDrainMs = 420.0f;
struct Tracked {
  uptr id = 0;
  i32 life = 0;
  f32 shown = 0.0f;  // the share the lost part reaches down from
  u64 hit = 0;
  u64 seen = 0;
};
constinit std::array<Tracked, 32> g_tracked{};

f32 ms_since(u64 then, u64 now) noexcept {
  const u64 freq = platform::tick_frequency();
  return freq ? static_cast<f32>(now - then) * 1000.0f / static_cast<f32>(freq) : 0.0f;
}

// The share above the life still shown as lost.
f32 drained(const OverlayBar& b, f32 share, u64 now) noexcept {
  i32 slot = -1, free_slot = -1;
  for (usize i = 0; i < g_tracked.size() && slot < 0; ++i) {
    if (g_tracked[i].id == b.id && g_tracked[i].seen)
      slot = static_cast<i32>(i);
    else if (free_slot < 0 && (!g_tracked[i].seen || ms_since(g_tracked[i].seen, now) > 2000.0f))
      free_slot = static_cast<i32>(i);
  }
  if (slot < 0) {
    if (free_slot < 0)
      return share;
    slot = free_slot;
    g_tracked[static_cast<usize>(slot)] = Tracked{b.id, b.hp, share, 0, 0};
  }
  Tracked& t = g_tracked[static_cast<usize>(slot)];
  if (b.hp < t.life) {  // a hit: the lost part from where the bar showed it
    f32 from = t.shown;
    if (t.hit) {  // still draining from an earlier hit: from where that has got to
      f32 k = (ms_since(t.hit, now) - kDrainWaitMs) / kDrainMs;
      k = k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k;
      const f32 prev = b.max_hp > 0 ? static_cast<f32>(t.life) / static_cast<f32>(b.max_hp) : 0.0f;
      from = from + (prev - from) * (1.0f - (1.0f - k) * (1.0f - k));
    }
    t.shown = from;
    t.hit = now;
  } else if (b.hp > t.life) {  // healed: nothing lost
    t.hit = 0;
  }
  t.life = b.hp;
  t.seen = now;
  if (!t.hit)
    return t.shown = share;
  f32 k = (ms_since(t.hit, now) - kDrainWaitMs) / kDrainMs;
  if (k >= 1.0f) {
    t.hit = 0;
    return t.shown = share;
  }
  k = std::max(k, 0.0f);
  return t.shown + (share - t.shown) * (1.0f - (1.0f - k) * (1.0f - k));
}

// Projects the bars on screen into `out`, nearest last, and asks scene depth for 4 probes along
// each enemy's body (25%, 50%, 75% and 100% of its height). Returns how many are on screen.
usize project_bars(const View& v, std::span<ProjectedBar, kMaxOverlayBars> out) noexcept {
  const auto& ov = v.ov;
  usize n = 0;
  std::array<DepthBarProbe, 64> probes{};
  usize n_probes = 0;
  const Vec3 cam_fwd{ov.view_proj.m[3][0], ov.view_proj.m[3][1], ov.view_proj.m[3][2]};

  std::array<std::array<DepthBarProbe, 4>, kMaxOverlayBars> bar_probes{};
  std::array<u8, kMaxOverlayBars> bar_n{};
  for (usize i = 0; i < ov.bars.size() && n < kMaxOverlayBars; ++i) {
    const auto& bar = ov.bars[i];
    const Vec4 c = ov.view_proj.mul({bar.world_pos.x, bar.world_pos.y, bar.world_pos.z, 1.0f});
    if (c.w < 0.05f)
      continue;
    const f32 inv_w = 1.0f / c.w;
    const f32 sx = (c.x * inv_w * 0.5f + 0.5f);
    const f32 sy = (0.5f - c.y * inv_w * 0.5f);
    if (sx < -0.05f || sx > 1.05f || sy < -0.05f || sy > 1.05f)
      continue;
    const usize at = n;
    out[n++] = ProjectedBar{i, sx, sy, c.w, at};

    if (bar.xray || bar.id == 0)
      continue;
    constexpr f32 kHiddenM = 0.5f;
    constexpr f32 kHiddenShare = 0.04f;
    for (int k = 1; k <= 4; ++k) {
      const f32 f = static_cast<f32>(k) * 0.25f;
      const Vec3 up = bar.base_pos + (bar.world_pos - bar.base_pos) * f;
      const Vec4 pc = ov.view_proj.mul({up.x, up.y, up.z, 1.0f});
      if (pc.w < 0.05f)
        continue;
      const f32 psx = (pc.x / pc.w) * 0.5f + 0.5f;
      const f32 psy = 0.5f - (pc.y / pc.w) * 0.5f;
      if (psx < 0.0f || psx > 1.0f || psy < 0.0f || psy > 1.0f)
        continue;
      const f32 margin = kHiddenM + kHiddenShare * pc.w;
      const Vec3 shifted = up - cam_fwd * margin;
      const Vec4 sc = ov.view_proj.mul({shifted.x, shifted.y, shifted.z, 1.0f});
      const f32 ref_d = sc.w > 0.01f ? std::clamp(sc.z / sc.w, 0.0f, 1.0f) : 0.0f;
      bar_probes[at][bar_n[at]++] = DepthBarProbe{bar.id, psx, psy, ref_d, pc.w};
    }
  }

  // Back-to-front (farthest first).
  for (usize i = 1; i < n; ++i) {
    const ProjectedBar key = out[i];
    usize j = i;
    while (j > 0 && out[j - 1].dist < key.dist) {
      out[j] = out[j - 1];
      --j;
    }
    out[j] = key;
  }
  // scene depth looks at the first bars asked for: the nearest first (its 16 nearest)
  for (usize i = n; i-- > 0;)
    for (u8 k = 0; k < bar_n[out[i].probes] && n_probes < 64u; ++k)
      probes[n_probes++] = bar_probes[out[i].probes][k];
  scene_depth_ask_bars({probes.data(), n_probes});
  return n;
}

// The life a segment stands for: 1 while the most is within 12 segments, else the smallest round
// step that keeps them within it (a Stalfos' 18 in 9 of 2).
i32 life_step(i32 max) noexcept {
  constexpr i32 kMaxSegments = 12;
  constexpr auto kSteps = std::to_array<i32>({1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000});
  for (const i32 step : kSteps)
    if ((max + step - 1) / step <= kMaxSegments)
      return step;
  return (max + kMaxSegments - 1) / kMaxSegments;
}

// The game's gauge pictures for the bars (else, without them, plain bars in their colours).
bool bar_pictures() noexcept {
  return game_pic_ready(GamePic::GaugeBase) && game_pic_ready(GamePic::GaugeFill) &&
         game_pic_ready(GamePic::GaugeFrame) && game_pic_ready(GamePic::Plate) &&
         game_pic_ready(GamePic::PlateRim);
}

// MpGaugeCenter (1024 x 43) is 16 segments of 64 texels: a light edge (their first 4), the body, a
// dark divider (their last 7).
constexpr f32 kFillTexW = 1024.0f, kFillTexH = 43.0f, kSegTex = 64.0f, kSegEdge = 4.0f, kSegDivider = 7.0f;
constexpr f32 kSegBodyFrom = 8.0f, kSegBodyTo = 52.0f;  // a body's even middle

// A part of the fill's picture (s0..s1 across) at x, w wide, cut to lo..hi across; mapped (the lost
// part) or tinted.
void fill_piece(f32 x, f32 y, f32 w, f32 h, f32 s0, f32 s1, f32 lo, f32 hi, GpuColor tint,
                const GpuColor* map) noexcept {
  const f32 a = std::max(lo, x), b = std::min(hi, x + w);
  if (w <= 0.0f || b - a < 0.01f)
    return;
  const std::array<f32, 4> crop = {s0 + (s1 - s0) * (a - x) / w, 0.0f, s0 + (s1 - s0) * (b - x) / w, 1.0f};
  if (map)
    push_game_pic_mapped(GamePic::GaugeFill, a, y, b - a, h, crop, map[0], map[1], tint.a);
  else
    push_game_pic(GamePic::GaugeFill, a, y, b - a, h, crop, tint);
}

// The fill's segments over the shares lo..hi of the meter (fx, fy, fw x fh), each a step of the
// most's life: from the gauge's picture (an edge, its body in tiles of the picture's bodies' even
// middles, a divider), else plain with a darker line closing each.
void segments(f32 fx, f32 fy, f32 fw, f32 fh, i32 max, f32 lo, f32 hi, GpuColor tint, const GpuColor* map,
              bool pictures) noexcept {
  if (max <= 0 || hi <= lo)
    return;
  const i32 step = life_step(max);
  const i32 n = (max + step - 1) / step;
  const f32 k = fh / kFillTexH;
  const f32 cut_lo = fx + fw * lo, cut_hi = fx + fw * hi;
  for (i32 i = 0; i < n; ++i) {
    const i32 end = std::min(max, (i + 1) * step);
    const f32 s0 = fx + fw * static_cast<f32>(i * step) / static_cast<f32>(max);
    const f32 s1 = fx + fw * static_cast<f32>(end) / static_cast<f32>(max);
    const f32 sw = s1 - s0;
    if (s1 <= cut_lo || s0 >= cut_hi)
      continue;
    f32 e = kSegEdge * k, d = kSegDivider * k;
    if (e + d > sw * 0.6f) {  // a narrow segment keeps its body
      const f32 f = sw * 0.6f / (e + d);
      e *= f;
      d *= f;
    }
    if (!pictures) {
      const GpuColor dark{tint.r * 0.45f, tint.g * 0.45f, tint.b * 0.45f, tint.a};
      const f32 a = std::max(cut_lo, s0);
      const f32 b = std::min(cut_hi, s1 - d);
      if (b > a)
        push_rect(a, fy, b - a, fh, tint);
      if (s1 - d < cut_hi)
        push_rect(s1 - d, fy, std::min(cut_hi, s1) - (s1 - d), fh, dark);
      continue;
    }
    const f32 t0 = static_cast<f32>(1 + i % 14) * kSegTex;  // one of the picture's inner segments
    fill_piece(s0, fy, e, fh, t0 / kFillTexW, (t0 + kSegEdge) / kFillTexW, cut_lo, cut_hi, tint, map);
    const f32 tile = (kSegBodyTo - kSegBodyFrom) * k, body = sw - e - d;
    const i32 tiles = body > 0.0f ? static_cast<i32>(body / tile + 0.999f) : 0;
    for (i32 j = 0; j < tiles; ++j) {  // each from another of the picture's segments, the last one cut
      const f32 tx = s0 + e + static_cast<f32>(j) * tile;
      const f32 tw = j + 1 < tiles ? tile : body - static_cast<f32>(j) * tile;
      const f32 u0 = static_cast<f32>(1 + (i * 5 + j) % 14) * kSegTex + kSegBodyFrom;
      fill_piece(tx, fy, tw, fh, u0 / kFillTexW, (u0 + (kSegBodyTo - kSegBodyFrom) * tw / tile) / kFillTexW,
                 cut_lo, cut_hi, tint, map);
    }
    fill_piece(s1 - d, fy, d, fh, (t0 + kSegTex - kSegDivider) / kFillTexW, (t0 + kSegTex) / kFillTexW, cut_lo,
               cut_hi, tint, map);
  }
}

// A picture stretched across, its first and last `cap` of it (as fractions of its width) kept at
// its height's scale (aspect: the picture's height to its width).
void stretched(GamePic pic, f32 x, f32 y, f32 w, f32 h, f32 cap, f32 aspect, GpuColor colour) noexcept {
  f32 end = cap * h / aspect;
  if (2.0f * end > w)
    end = w / 2.0f;
  const std::array<f32, 4> xs = {x, x + end, x + w - end, x + w}, ss = {0.0f, cap, 1.0f - cap, 1.0f};
  for (int i = 0; i < 3; ++i) {
    const std::array<f32, 4> crop = {ss[i], 0.0f, ss[i + 1], 1.0f};
    if (xs[i + 1] > xs[i])
      push_game_pic(pic, xs[i], y, xs[i + 1] - xs[i], h, crop, colour);
  }
}

// The em whose digits are `cap` pixels high.
i32 em_for_digits(f32 cap) noexcept {
  i32 em = static_cast<i32>(cap / 0.72f + 0.5f);
  if (const auto* g = game_font_glyph(FontFace::Bold, '0', em); g && g->h > 0)
    em = static_cast<i32>(static_cast<f32>(em) * cap / static_cast<f32>(g->h) + 0.5f);
  return std::max(6, em);
}

// One HP bar at `pb` with opacity `occ` (gz's plain bar, as without the game's gauge pictures):
// the meter 196 long at 1080 lines, its track, the lost part draining in pale gold, the life in red
// (glowing slowly below a quarter), its frame; the life over the most on a plate above it, the
// slash lifted to the digits' middle.
void draw_bar(const View& v, const ProjectedBar& pb, f32 occ, f32 low_glow, u64 now) noexcept {
  const auto& bar = v.ov.bars[pb.idx];
  const f32 px = v.px_scale;
  const f32 bw = 196.0f * px;
  const f32 bh = bw * (21.0f / 507.0f * 1.4f);
  // its bottom at the head, on whole pixels (its rims flickered at fractions of a pixel)
  const f32 cx = static_cast<f32>(static_cast<i32>(pb.sx * v.sw + 0.5f));
  const f32 x = static_cast<f32>(static_cast<i32>(cx - bw * 0.5f + 0.5f));
  const f32 y = static_cast<f32>(static_cast<i32>(pb.sy * v.sh - bh + 0.5f));

  const bool pictures = bar_pictures();
  if (pictures && game_pic_ready(GamePic::GaugeShadow)) {
    // MpGaugeSh is the shadow's left end, 160 x 80, soft all round: drawn at the meter's scale, its
    // left end and the same mirrored for the right with its plain middle stretched between, so it
    // reaches as far past the meter's ends as past its top and bottom.
    const f32 k = bh / 21.0f, sh = 80.0f * k, sy = y + bh / 2.0f - sh / 2.0f, end = 40.0f * k;
    const f32 sx = x - 23.5f * k, sw = bw + 2.0f * 23.5f * k;
    static constexpr std::array<f32, 4> kLeft = {0.0f, 0.0f, 0.25f, 1.0f}, kMid = {0.5f, 0.0f, 0.9f, 1.0f},
                                        kRight = {0.25f, 0.0f, 0.0f, 1.0f};
    const GpuColor shadow{0.0f, 0.0f, 0.0f, 0.35f * occ};
    push_game_pic(GamePic::GaugeShadow, sx, sy, end, sh, kLeft, shadow);
    push_game_pic(GamePic::GaugeShadow, sx + end, sy, sw - 2.0f * end, sh, kMid, shadow);
    push_game_pic(GamePic::GaugeShadow, sx + sw - end, sy, end, sh, kRight, shadow);
  }
  static constexpr std::array<f32, 4> kAll = {0.0f, 0.0f, 1.0f, 1.0f};
  const GpuColor track{0.16f, 0.13f, 0.11f, 0.92f * occ}, rim{0.93f, 0.88f, 0.76f, occ};
  if (pictures)
    push_game_pic(GamePic::GaugeBase, x, y, bw, bh, kAll, track);
  else
    push_rect(x, y, bw, bh, track);
  const f32 inset = bh * 0.16f;
  const f32 fx = x + inset, fy = y + inset, fw = bw - 2.0f * inset, fh = bh - 2.0f * inset;
  const f32 share = std::clamp(bar.hp_frac, 0.0f, 1.0f);
  const f32 lost = std::clamp(drained(bar, share, now), 0.0f, 1.0f);
  if (lost > share) {  // the lost part, pale gold, draining
    const std::array<GpuColor, 2> pale = {{{0.86f, 0.70f, 0.42f, 0.0f}, {1.0f, 0.95f, 0.78f, 1.0f}}};
    segments(fx, fy, fw, fh, bar.max_hp, share, lost, GpuColor{0.96f, 0.86f, 0.62f, occ}, pale.data(), pictures);
  }
  if (share > 0.0f) {
    const f32 g = share < 0.25f ? low_glow : 1.0f;
    // the magic meter's green, red and green swapped, its blue taken out too, for the hearts' red
    const GpuColor red = pictures ? GpuColor{1.25f * g, 0.85f * g, 0.38f * g, occ}
                                  : GpuColor{0.82f * g, 0.17f * g, 0.13f * g, occ};
    segments(fx, fy, fw, fh, bar.max_hp, 0.0f, share, red, nullptr, pictures);
  }
  if (pictures)
    push_game_pic(GamePic::GaugeFrame, x, y, bw, bh, kAll, rim);
  else
    push_rect_outline(x, y, bw, bh, std::max(1.0f, inset * 0.6f), rim);

  // the life over the most, on the counters' plate
  if (bar.label.empty())
    return;
  const std::string_view text = bar.label.view();
  const i32 em = em_for_digits(13.0f * px);
  const f32 tw = measure_text(text, FontFace::Bold, em);
  const f32 ph = 24.0f * px, pw = tw + ph * 1.6f;
  const f32 ply = static_cast<f32>(static_cast<i32>(y - 3.0f * px - ph + 0.5f));
  const f32 plx = static_cast<f32>(static_cast<i32>(cx - pw * 0.5f + 0.5f));
  const GpuColor plate{0.07f, 0.06f, 0.05f, 0.88f * occ};
  if (pictures) {
    stretched(GamePic::Plate, plx, ply, pw, ph, 0.2f, 80.0f / 280.0f, plate);
    stretched(GamePic::PlateRim, plx, ply, pw, ph, 0.2f, 80.0f / 280.0f, GpuColor{0.93f, 0.84f, 0.58f, 0.9f * occ});
  } else {
    push_rect(plx, ply, pw, ph, plate);
  }
  // the digits centred on the plate; the type's slash reaches below them, so it's lifted to their
  // middle, as a font's forms for figures have it
  const auto* digit = game_font_glyph(FontFace::Bold, '0', em);
  const auto* slash = game_font_glyph(FontFace::Bold, '/', em);
  const f32 mid = digit && digit->h > 0 ? static_cast<f32>(digit->yoff) + static_cast<f32>(digit->h) * 0.5f
                                        : static_cast<f32>(em) * -0.33f;
  const f32 lift = slash && slash->h > 0
                       ? static_cast<f32>(static_cast<i32>(static_cast<f32>(slash->yoff) +
                                                           static_cast<f32>(slash->h) * 0.5f - mid + 0.5f))
                       : 0.0f;
  // push_text puts the em's middle at y + em / 2: the baseline at y + ascent.
  const f32 asc = static_cast<f32>(game_font_ascent(FontFace::Bold, em));
  const f32 baseline = static_cast<f32>(static_cast<i32>(ply + ph * 0.5f - mid + 0.5f));
  const f32 sh = std::max(1.0f, px);
  f32 tx = static_cast<f32>(static_cast<i32>(cx - tw * 0.5f + 0.5f));
  for (usize i = 0; i < text.size(); ++i) {
    const std::string_view ch = sv_slice(text, i, 1);
    const f32 gy = baseline - asc - (text[i] == '/' ? lift : 0.0f);
    push_text(tx + sh, gy + sh, ch, FontFace::Bold, em, GpuColor{0.0f, 0.0f, 0.0f, 0.45f * occ});
    push_text(tx, gy, ch, FontFace::Bold, em, GpuColor{1.0f, 1.0f, 1.0f, occ});
    tx += measure_text(ch, FontFace::Bold, em);
  }
}

// 3. Floating enemy HP bars with scene_depth 4-probe occlusion.
void emit_bars(const View& v) noexcept {
  const u64 now = platform::monotonic_ticks();
  std::array<ProjectedBar, kMaxOverlayBars> bars{};
  const usize n = project_bars(v, bars);

  const u64 freq = platform::tick_frequency();
  const u64 pulse_period = freq > 0 ? (freq * 6u / 5u) : 1u;
  const f32 pulse_t = static_cast<f32>(now % pulse_period) / static_cast<f32>(pulse_period);
  const f32 low_glow = 1.25f - 0.25f * (2.0f * (pulse_t < 0.5f ? pulse_t : 1.0f - pulse_t));

  // The nearest kMaxBarsDrawn (the last of the list), farthest first; short of quads, the farthest
  // are left out.
  usize most = quad_count() < g_quad_end ? (g_quad_end - quad_count()) / kBarQuads : 0;
  most = std::min(kMaxBarsDrawn, most);
  for (usize i = n > most ? n - most : 0; i < n; ++i) {
    const auto& bar = v.ov.bars[bars[i].idx];
    const uptr bar_id = bar.id != 0 ? bar.id : static_cast<uptr>(bar.probe_slot + 1);
    const f32 occ = (bar.xray ? 1.0f : scene_depth_bar_alpha(bar_id, now)) * v.ov.fade;
    if (occ > 0.004f)
      draw_bar(v, bars[i], occ, low_glow, now);
  }
}

// 4. 3D world labels.
void emit_labels(const View& v) noexcept {
  for (const auto& lbl : v.ov.labels) {
    if (quad_count() + 24u >= g_quad_end)
      break;
    auto p = project_world_point(v.ov.view_proj, lbl.pos, v.tex_w, v.tex_h);
    if (!p.has_value())
      continue;
    if (p->x < -120.0f || p->x > v.sw + 120.0f || p->y < -60.0f || p->y > v.sh + 60.0f)
      continue;
    const i32 lpx = static_cast<i32>(18.0f * v.px_scale + 0.5f);
    GpuColor col = rgba_to_gpu(lbl.rgba);
    col.a *= v.ov.fade;
    push_text(p->x, p->y, lbl.text.view(), FontFace::Regular, std::max(12, lpx), col);
  }
}

}  // namespace

void emit_overlay3d_gpu(const Overlay3DList& ov, i32 tex_w, i32 tex_h, bool panels,
                        bool pause_icon) noexcept {
  if (!ov.has_camera)
    return;
  g_quad_end = panels ? kFrameQuads - kPanelQuads : kFrameQuads;
  const usize n_bars = std::min<usize>(ov.bars.size(), kMaxBarsDrawn);
  const usize taken = quad_count() + (pause_icon ? kPauseQuads : 0) + n_bars * kBarQuads;
  const f32 sh = static_cast<f32>(tex_h);
  const View v{ov,
               tex_w,
               tex_h,
               static_cast<f32>(tex_w),
               sh,
               sh / 1080.0f,
               scene_depth_active(),
               link_depth_active(),
               g_quad_end > taken ? g_quad_end - taken : 0};
  if (v.layered)
    set_world_view(ov.view_proj);
  const usize faces = emit_tris(v);
  emit_lines(v, v.for_lines > faces ? v.for_lines - faces : 0);
  emit_bars(v);
  emit_labels(v);
  g_quad_end = kFrameQuads;
}

}  // namespace gz::render::gpu
