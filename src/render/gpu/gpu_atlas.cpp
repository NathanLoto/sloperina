#include <algorithm>
#include <cstring>
#include <string_view>

#include "platform/log.hpp"
#include "render/gpu/gpu_state.hpp"

namespace gz::render {

using namespace gz::render::gpu;
using namespace gz::render::gpu::detail;
using namespace gz::render::theme;  // the UI palette

namespace {

void paint_line_profile(u8* base, i32 ax, i32 ay, i32 w, i32 h) noexcept {
  // Smooth symmetric vertical anti-aliased line profile.
  const f32 mid = static_cast<f32>(h) * 0.5f;
  paint_rg8(base, ax, ay, w, h, [&](f32, f32 fy) {
    const f32 d = (fy - mid) / mid;
    const f32 ad = d < 0.0f ? -d : d;
    // Solid core up to 0.5, smooth falloff to 0 at 1.0.
    f32 a = 1.0f;
    if (ad >= 1.0f)
      a = 0.0f;
    else if (ad > 0.5f)
      a = smooth((1.0f - ad) / 0.5f);
    return Rg8{255u, cov8(std::clamp(a, 0.0f, 1.0f))};
  });
}

void paint_tri_mask(u8* base, i32 ax, i32 ay, i32 w, i32 h) noexcept {
  // Right triangle mask in [0,1]^2 where u + v <= 1, anti-aliased along the hypotenuse.
  const f32 inv_w = 1.0f / static_cast<f32>(w);
  const f32 inv_h = 1.0f / static_cast<f32>(h);
  const f32 aa = 1.25f * inv_w;
  paint_rg8(base, ax, ay, w, h, [&](f32 fx, f32 fy) {
    const f32 d = 1.0f - (fx * inv_w + fy * inv_h);
    return Rg8{255u, cov8(std::clamp(d / aa + 0.5f, 0.0f, 1.0f))};
  });
}

}  // namespace

namespace gpu {

void mark_dirty(i32 ay, i32 h) noexcept;

namespace {

usize atlas_hash(u32 key) noexcept {
  const u32 h = key * 2654435761u;
  return (h ^ h >> 15) & (kAtlasSlots - 1);
}

const AtlasEntry* atlas_find(u32 key) noexcept {
  for (usize probe = 0, i = atlas_hash(key); probe < kAtlasSlots; ++probe, i = (i + 1) & (kAtlasSlots - 1)) {
    const u16 at = g_atlas_index[i];
    if (at == 0)
      return nullptr;
    if (g_atlas_map[at - 1u].key == key)
      return &g_atlas_map[at - 1u];
  }
  return nullptr;
}

// A new entry for `key` (alloc_atlas_slot has made sure there's room).
AtlasEntry& atlas_add(u32 key) noexcept {
  const usize n = g_atlas_count++;
  usize i = atlas_hash(key);
  while (g_atlas_index[i] != 0)
    i = (i + 1) & (kAtlasSlots - 1);
  g_atlas_index[i] = static_cast<u16>(n + 1);
  return g_atlas_map[n];
}

}  // namespace

// Shelf-allocates a w x h slot (plus a 1px gutter, cleared); false when the atlas is full (it
// starts afresh at the next frame: reset_full_atlas).
bool alloc_atlas_slot(i32 w, i32 h, i32& ax, i32& ay) noexcept {
  if (g_atlas_full || g_atlas_count >= g_atlas_map.size()) {
    g_atlas_full = true;
    return false;
  }
  i32 x = g_atlas_cx, y = g_atlas_cy, row_h = g_atlas_row_h;
  if (x + w + 1 >= kAtlasW) {
    x = 1;
    y += row_h + 1;
    row_h = 0;
  }
  if (y + h + 1 >= kAtlasH) {
    g_atlas_full = true;
    return false;
  }
  ax = x;
  ay = y;
  g_atlas_cx = x + w + 1;
  g_atlas_cy = y;
  g_atlas_row_h = std::max(row_h, h);
  u8* staging = g_data_mem.data() + g_off_staging;
  for (i32 r = 0; r <= h; ++r)
    std::memset(staging + static_cast<usize>(y + r) * kAtlasStride + static_cast<usize>(x) * 2u, 0,
                static_cast<usize>(w + 1) * 2u);
  mark_dirty(y, h + 1);
  return true;
}

void reset_full_atlas() noexcept {
  if (!g_atlas_full)
    return;
  g_atlas_count = 0;
  g_atlas_index.fill(0);
  g_atlas_cx = 1;
  g_atlas_cy = 1;
  g_atlas_row_h = 0;
  g_atlas_full = false;
  platform::log_raw("gpu drawing: the glyph atlas was full; started afresh");
}

void mark_dirty(i32 ay, i32 h) noexcept {
  if (ay < g_dirty_y0) g_dirty_y0 = ay;
  if (ay + h > g_dirty_y1) g_dirty_y1 = ay + h;
}

const AtlasEntry* get_or_paint_shape(u32 key, i32 w, i32 h,
                                     void (*paint)(u8* staging_base, i32 ax, i32 ay, i32 w,
                                                   i32 h) noexcept) noexcept {
  if (const AtlasEntry* found = atlas_find(key))
    return found;
  if (w <= 0 || h <= 0 || w >= kAtlasW - 4 || h >= kAtlasH - 4)
    return nullptr;
  i32 ax, ay;
  if (!alloc_atlas_slot(w, h, ax, ay))
    return nullptr;

  paint(g_data_mem.data() + g_off_staging, ax, ay, w, h);
  mark_dirty(ay, h);

  AtlasEntry& e = atlas_add(key);
  e = AtlasEntry{key, ax, ay, w, h};
  return &e;
}

const AtlasEntry* get_or_paint_shape_arg(
    u32 key, i32 w, i32 h,
    void (*paint)(u8* staging_base, i32 ax, i32 ay, i32 w, i32 h, const void* arg) noexcept,
    const void* arg) noexcept {
  if (const AtlasEntry* found = atlas_find(key))
    return found;
  if (w <= 0 || h <= 0 || w >= kAtlasW - 4 || h >= kAtlasH - 4)
    return nullptr;
  i32 ax, ay;
  if (!alloc_atlas_slot(w, h, ax, ay))
    return nullptr;

  paint(g_data_mem.data() + g_off_staging, ax, ay, w, h, arg);
  mark_dirty(ay, h);

  AtlasEntry& e = atlas_add(key);
  e = AtlasEntry{key, ax, ay, w, h};
  return &e;
}

void push_ctrl_image(int dev, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& st, GpuColor col) noexcept {
  if (dev < 0 || dev > 2 || !g_ctrl_ok[dev] || w <= 0.0f || h <= 0.0f || g_n_quads >= kFrameQuads)
    return;
  Quad& q = g_quads[g_n_quads++];
  q = make_quad(x, y, w, h, col);
  q.u0 = st[0];
  q.v0 = st[1];
  q.u1 = st[2];
  q.v1 = st[3];
  q.textured = true;
  q.tex_slot = static_cast<u8>(2 + dev);
}

bool game_pic_ready(GamePic pic) noexcept {
  const usize i = static_cast<usize>(pic) - 1;
  return pic != GamePic::None && i < kSharedPics && g_ctrl_ok[i];
}

void push_game_pic(GamePic pic, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& crop, GpuColor col) noexcept {
  if (!game_pic_ready(pic) || w <= 0.0f || h <= 0.0f || g_n_quads >= kFrameQuads)
    return;
  const usize i = static_cast<usize>(pic) - 1;
  Quad& q = g_quads[g_n_quads++];
  q = make_quad(x, y, w, h, col);
  q.u0 = crop[0];
  q.v0 = crop[1];
  q.u1 = crop[2];
  q.v1 = crop[3];
  q.textured = true;
  q.tex_slot = pic_tex_slot(i);
}

void push_game_pic_mapped(GamePic pic, f32 x, f32 y, f32 w, f32 h, const std::array<f32, 4>& crop, GpuColor black,
                          GpuColor white, f32 alpha) noexcept {
  const auto same = [](GpuColor a, GpuColor b) noexcept {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
  };
  const ColourMapping* mapping =
      g_mappings.find([&](const ColourMapping& c) noexcept { return same(c.black, black) && same(c.white, white); });
  if (!mapping)
    mapping = g_mappings.emplace_back(ColourMapping{black, white});
  if (!mapping)
    return;
  const usize m = static_cast<usize>(mapping - g_mappings.data());
  const usize before = g_n_quads;
  push_game_pic(pic, x, y, w, h, crop, GpuColor{1.0f, 1.0f, 1.0f, alpha});
  if (g_n_quads > before)
    g_quads[g_n_quads - 1].material = static_cast<u8>(m + 1);
}

void push_atlas_entry(const AtlasEntry* ae, f32 x, f32 y, f32 w, f32 h, GpuColor c) noexcept {
  if (!ae || g_n_quads >= kFrameQuads)
    return;
  Quad& q = g_quads[g_n_quads++];
  q = make_quad(x, y, w, h, c);
  q.u0 = static_cast<f32>(ae->x) / static_cast<f32>(kAtlasW);
  q.v0 = static_cast<f32>(ae->y) / static_cast<f32>(kAtlasH);
  q.u1 = static_cast<f32>(ae->x + ae->w) / static_cast<f32>(kAtlasW);
  q.v1 = static_cast<f32>(ae->y + ae->h) / static_cast<f32>(kAtlasH);
  q.textured = true;
}

namespace {

constexpr u32 kPlainGlyph = 1u << 19;  // in a glyph's key: the glyph alone, without its shadow
constexpr f32 kShadowAlpha = 0.55f;

// A glyph and its shadow as one image: the shadow is the glyph again, black at kShadowAlpha, `d`
// texels right and down (a soft shadow that grows with the type), under the glyph. Where the glyph
// covers g and the shadow s, the glyph in colour C over the shadow is C g / a at coverage
// a = g + s (1 - g): the texel's luminance is g / a and its coverage a. `plain`: the glyph alone.
const AtlasEntry* atlas_glyph(const RasterGlyph& rg, bool plain) noexcept {
  const u32 key = plain ? rg.key | kPlainGlyph : rg.key;
  if (const AtlasEntry* found = atlas_find(key))
    return found;
  if (!rg.bitmap || rg.w <= 0 || rg.h <= 0)
    return nullptr;
  const i32 em = static_cast<i32>((rg.key >> 20) & 0xFFu);
  const f32 dd = std::max(1.0f, static_cast<f32>(em) / 14.0f);
  const i32 d = plain ? 0 : static_cast<i32>(dd + 0.5f);
  const i32 pw = rg.w + d;
  const i32 ph = rg.h + d;
  i32 ax, ay;
  if (!alloc_atlas_slot(pw, ph, ax, ay))
    return nullptr;
  const u32 shadow_alpha = static_cast<u32>(kShadowAlpha * 255.0f + 0.5f);
  u8* staging = g_data_mem.data() + g_off_staging;
  for (i32 y = 0; y < ph; ++y) {
    u8* row = staging + static_cast<usize>(ay + y) * kAtlasStride + static_cast<usize>(ax) * 2u;
    for (i32 x = 0; x < pw; ++x) {
      const u32 g = x < rg.w && y < rg.h
                        ? rg.bitmap[static_cast<usize>(y) * static_cast<usize>(rg.w) + static_cast<usize>(x)]
                        : 0u;
      const u32 sh = !plain && x >= d && y >= d
                         ? rg.bitmap[static_cast<usize>(y - d) * static_cast<usize>(rg.w) +
                                     static_cast<usize>(x - d)] *
                               shadow_alpha / 255u
                         : 0u;
      const u32 cov = g + sh * (255u - g) / 255u;
      row[static_cast<usize>(x) * 2u + 0u] = static_cast<u8>(cov ? (g * 255u + cov / 2u) / cov : 255u);
      row[static_cast<usize>(x) * 2u + 1u] = static_cast<u8>(cov);
    }
  }
  mark_dirty(ay, ph);
  AtlasEntry& e = atlas_add(key);
  e = AtlasEntry{key, ax, ay, pw, ph};
  return &e;
}

}  // namespace

const AtlasEntry* get_atlas_glyph(const RasterGlyph& rg) noexcept { return atlas_glyph(rg, false); }
const AtlasEntry* get_atlas_glyph_plain(const RasterGlyph& rg) noexcept { return atlas_glyph(rg, true); }

// The text's width, kerned, its pen moving in 1/64 pixel as gz's does.
f32 measure_text(std::string_view text, FontFace face, i32 px_h) noexcept {
  f32 icons = 0.0f;
  i32 x64 = 0;
  u32 prev = 0;
  for (usize i = 0; i < text.size(); ++i) {
    const u32 cp = static_cast<u8>(text[i]);
    if (is_text_icon(static_cast<u8>(cp))) {
      int cells = 1;
      i += text_icon_len(text, i, cells) - 1;
      icons += draw_text_icon(static_cast<u8>(cp), cells, 0.0f, 0.0f, px_h, {}, false);
      prev = 0;
      continue;
    }
    if (prev != 0)
      x64 += game_font_kern64(face, prev, cp, px_h);
    const auto* rg = game_font_glyph(face, cp, px_h);
    if (!rg)
      rg = game_font_glyph(FontFace::Regular, '?', px_h);
    if (rg)
      x64 += rg->advance64;
    prev = cp;
  }
  return icons + static_cast<f32>(x64) / 64.0f;
}

namespace {

// The middle of the text's capitals, from the top of its line: where an icon among it is centred.
f32 text_icon_mid(FontFace face, i32 px_h) noexcept {
  const i32 asc = game_font_ascent(face, px_h);
  if (const auto* h = game_font_glyph(face, 'H', px_h); h && h->h > 0)
    return static_cast<f32>(asc + h->yoff) + static_cast<f32>(h->h) * 0.5f;
  return static_cast<f32>(px_h) * 0.5f;
}

}  // namespace

// One glyph at the pen x, its baseline at `baseline`: pixel-aligned, as the glyph
// was rasterised. Returns its advance in 1/64 pixel (0 when it has no glyph).
i32 push_glyph(FontFace face, u32 cp, i32 px_h, f32 x, f32 baseline, GpuColor c, GlyphShadow shadow) noexcept {
  const auto* rg = game_font_glyph(face, cp, px_h);
  if (!rg)
    return 0;
  if (const auto* ae = shadow == GlyphShadow::Off ? get_atlas_glyph_plain(*rg) : get_atlas_glyph(*rg))
    push_atlas_entry(ae, static_cast<f32>(static_cast<i32>(x + 0.5f) + rg->xoff), baseline + static_cast<f32>(rg->yoff),
                     static_cast<f32>(ae->w), static_cast<f32>(ae->h), c);
  return rg->advance64;
}

// `text` at x with its baseline at `baseline`: one face (a character it lacks as
// the regular '?'), kerned, the pen in 1/64 pixel. Returns its width.
f32 push_run(f32 x, f32 baseline, std::string_view text, FontFace face, i32 px_h, GpuColor c,
             GlyphShadow shadow) noexcept {
  i32 x64 = 0;
  for (usize i = 0; i < text.size(); ++i) {
    const u32 cp = static_cast<u8>(text[i]);
    FontFace f = face;
    u32 shown = cp;
    if (!game_font_glyph(face, cp, px_h)) {
      f = FontFace::Regular;
      shown = '?';
    }
    x64 += push_glyph(f, shown, px_h, x + static_cast<f32>(x64) / 64.0f, baseline, c, shadow);
    if (i + 1 < text.size())
      x64 += game_font_kern64(face, cp, static_cast<u8>(text[i + 1]), px_h);
  }
  return static_cast<f32>(x64) / 64.0f;
}

void push_text_scaled(f32 x, f32 y, std::string_view text, FontFace face, i32 px_h, GpuColor c,
                      f32 scale_about_start) noexcept {
  const i32 asc = game_font_ascent(face, px_h);
  const f32 mid_y = y + static_cast<f32>(px_h) * 0.5f;
  const bool plain = scale_about_start == 1.0f;
  f32 icons = 0.0f;
  i32 x64 = 0;
  u32 prev = 0;
  for (usize i = 0; i < text.size(); ++i) {
    const u32 cp = static_cast<u8>(text[i]);
    if (is_text_icon(static_cast<u8>(cp))) {
      int cells = 1;
      i += text_icon_len(text, i, cells) - 1;
      const f32 cx = icons + static_cast<f32>(x64) / 64.0f;
      const f32 icon_mid = mid_y + (text_icon_mid(face, px_h) - static_cast<f32>(px_h) * 0.5f) * scale_about_start;
      icons += draw_text_icon(static_cast<u8>(cp), cells, x + cx * scale_about_start, icon_mid,
                              static_cast<i32>(static_cast<f32>(px_h) * scale_about_start + 0.5f), c, true) /
               scale_about_start;
      prev = 0;
      continue;
    }
    if (prev != 0)
      x64 += game_font_kern64(face, prev, cp, px_h);
    const auto* rg = game_font_glyph(face, cp, px_h);
    if (!rg) {
      prev = cp;
      continue;
    }
    const f32 pen = icons + static_cast<f32>(x64) / 64.0f;
    if (plain) {
      push_glyph(face, cp, px_h, x + pen, y + static_cast<f32>(asc), c);
    } else if (const auto* ae = get_atlas_glyph(*rg)) {
      const f32 gx = pen + static_cast<f32>(rg->xoff);
      const f32 gy = static_cast<f32>(asc + rg->yoff) - static_cast<f32>(px_h) * 0.5f;
      push_atlas_entry(ae, x + gx * scale_about_start, mid_y + gy * scale_about_start,
                       static_cast<f32>(ae->w) * scale_about_start,
                       static_cast<f32>(ae->h) * scale_about_start, c);
    }
    x64 += rg->advance64;
    prev = cp;
  }
}

void push_text(f32 x, f32 y, std::string_view text, FontFace face, i32 px_h, GpuColor c) noexcept {
  push_text_scaled(x, y, text, face, px_h, c);
}


void push_line(f32 x0, f32 y0, f32 x1, f32 y1, f32 width, GpuColor col) noexcept {
  if (g_n_quads >= kFrameQuads || width <= 0.0f || col.a <= 0.001f)
    return;
  const f32 dx = x1 - x0;
  const f32 dy = y1 - y0;
  const f32 len = fast_sqrtf(dx * dx + dy * dy);
  if (len < 0.01f)
    return;
  constexpr u32 kLineProfileKey = 0x51000010u;
  const auto* ae = get_or_paint_shape(kLineProfileKey, 4, 32, paint_line_profile);
  if (!ae)
    return;
  const f32 h = width * 2.0f;
  const f32 c = dx / len;
  const f32 sn = dy / len;
  Quad q = make_quad(x0 + sn * (h * 0.5f), y0 - c * (h * 0.5f), len, h, col);
  q.custom_xform = true;
  q.m00 = c;
  q.m01 = -sn;
  q.m10 = sn;
  q.m11 = c;
  const f32 sm = (static_cast<f32>(ae->x) + 2.0f) / static_cast<f32>(kAtlasW);
  q.u0 = sm;
  q.u1 = sm;
  q.v0 = static_cast<f32>(ae->y) / static_cast<f32>(kAtlasH);
  q.v1 = static_cast<f32>(ae->y + ae->h) / static_cast<f32>(kAtlasH);
  q.textured = true;
  g_quads[g_n_quads++] = q;
}

void push_tri_2d(f32 ax, f32 ay, f32 bx, f32 by, f32 cx, f32 cy, GpuColor col) noexcept {
  if (g_n_quads >= kFrameQuads || col.a <= 0.001f)
    return;
  // Skip degenerate or huge off-screen triangles.
  const f32 area2 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
  if (area2 > -0.25f && area2 < 0.25f)
    return;
  constexpr u32 kTriMaskKey = 0x51000011u;
  const auto* ae = get_or_paint_shape(kTriMaskKey, 32, 32, paint_tri_mask);
  if (!ae)
    return;
  Quad q = make_quad(ax, ay, 1.0f, 1.0f, col);
  q.custom_xform = true;
  q.m00 = bx - ax;
  q.m01 = cx - ax;
  q.m10 = by - ay;
  q.m11 = cy - ay;
  q.u0 = static_cast<f32>(ae->x) / static_cast<f32>(kAtlasW);
  q.u1 = static_cast<f32>(ae->x + ae->w) / static_cast<f32>(kAtlasW);
  q.v0 = static_cast<f32>(ae->y) / static_cast<f32>(kAtlasH);
  q.v1 = static_cast<f32>(ae->y + ae->h) / static_cast<f32>(kAtlasH);
  q.textured = true;
  g_quads[g_n_quads++] = q;
}

}  // namespace gpu

}  // namespace gz::render
